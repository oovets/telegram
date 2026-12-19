/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_local.h"

#include "base/platform/mac/base_utilities_mac.h"
#include "base/timer.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QMimeDatabase>
#include <QtCore/QProcess>
#include <QtCore/QRegularExpression>
#include <QtCore/QSize>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtGui/QImage>
#include <QtGui/QImageReader>

#include <crl/crl.h>
#include <rpl/event_stream.h>

#include <sqlite3.h>

#import <Contacts/Contacts.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <thread>

namespace BlueBubbles {
namespace {

using Platform::NS2QString;
using Platform::Q2NSString;

constexpr auto kAppleEpochMs = qint64(978'307'200'000);
constexpr auto kChangeDebounce = crl::time(250);
constexpr auto kBusyTimeoutMs = 2000;
constexpr auto kAttachmentSizeLimit = qint64(1024) * 1024 * 1024;
constexpr auto kThumbnailMaxWidth = 2048;
constexpr auto kGroupAvatarSizeLimit = qint64(2) * 1024 * 1024;
constexpr auto kAttributedBodyLimit = 1024 * 1024;
constexpr auto kPayloadLimit = 1024 * 1024;
constexpr auto kPlistDepthLimit = 64;
constexpr auto kCopyChunkSize = qint64(1024) * 1024;
constexpr auto kContactsPromptTimeout = 120;
constexpr auto kContactsChangeDebounce = crl::time(1000);
constexpr auto kContactsMatchLimit = 512;
// Phone numbers match on their last digits; Workspace checks the rest.
constexpr auto kPhoneMatchDigits = 7;
// Covers the first Automation prompt, which waits for the user.
constexpr auto kSendScriptTimeout = 100'000;
constexpr auto kSendStartTimeout = 5'000;
constexpr auto kSendConfirmTimeout = crl::time(15'000);
constexpr auto kSendFailureCheck = crl::time(3'000);
constexpr auto kSendPollInterval = std::chrono::milliseconds(250);
constexpr auto kAttachmentConfirmTimeout = crl::time(30'000);
// Older unread messages are left over, not news.
constexpr auto kUnreadWindow = qint64(30) * 24 * 60 * 60 * 1000;
constexpr auto kStagingLifetime = 24 * 60 * 60;
// The CLI may wait for Messages to open and for the user to grant access.
constexpr auto kMacActionTimeout = 90'000;
constexpr auto kMacActionConfirmTimeout = crl::time(15'000);
constexpr auto kMacOutputLimit = 64 * 1024;
const auto kOsascript = u"/usr/bin/osascript"_q;
const auto kMacCli = u"/.local/libexec/tdesktop-imessage-cli"_q;
// Messages reads files from its own folder even where it may not read the
// folder the file was picked from, like Downloads.
const auto kAttachmentStaging = u"/Library/Messages/Attachments/Telegram"_q;

// Every argument has a prefix, so none can look like an osascript option.
// The first one is the text to send, the rest are chat ids to try.
constexpr auto kSendScript = R"(on run argv
	set messageText to text 3 thru -1 of (item 1 of argv)
	tell application "Messages"
		repeat with i from 2 to count of argv
			set targetId to text 3 thru -1 of (item i of argv)
			set targetChat to missing value
			try
				set targetChat to chat id targetId
				get id of targetChat
			on error number -1728
				set targetChat to missing value
			end try
			if targetChat is not missing value then
				send messageText to targetChat
				return "sent"
			end if
		end repeat
	end tell
	error "The chat was not found in Messages." number -1728
end run
)";

// The same, with the path of the file to send first.
constexpr auto kSendFileScript = R"(on run argv
	set theFile to POSIX file (text 3 thru -1 of (item 1 of argv))
	tell application "Messages"
		repeat with i from 2 to count of argv
			set targetId to text 3 thru -1 of (item i of argv)
			set targetChat to missing value
			try
				set targetChat to chat id targetId
				get id of targetChat
			on error number -1728
				set targetChat to missing value
			end try
			if targetChat is not missing value then
				send theFile to targetChat
				return "sent"
			end if
		end repeat
	end tell
	error "The chat was not found in Messages." number -1728
end run
)";

// The columns read from `message`. A column this macOS version lacks is
// selected as NULL, so a schema change degrades instead of failing.
enum class Column {
	RowId,
	Guid,
	Text,
	AttributedBody,
	HandleId,
	Service,
	Date,
	DateRead,
	DateDelivered,
	DateRetracted,
	IsFromMe,
	IsSystemMessage,
	IsServiceMessage,
	IsSpam,
	AssociatedMessageGuid,
	AssociatedMessageType,
	AssociatedMessageEmoji,
	ThreadOriginatorGuid,
	PayloadData,
	HandleAddress,
	Count,
};

constexpr auto kMessageColumns = std::array{
	"ROWID",
	"guid",
	"text",
	"attributedBody",
	"handle_id",
	"service",
	"date",
	"date_read",
	"date_delivered",
	"date_retracted",
	"is_from_me",
	"is_system_message",
	"is_service_message",
	"is_spam",
	"associated_message_guid",
	"associated_message_type",
	"associated_message_emoji",
	"thread_originator_guid",
	"payload_data",
};
static_assert(kMessageColumns.size() + 1 == size_t(Column::Count));

[[nodiscard]] qint64 UnixMs(qint64 apple) {
	if (apple <= 0) {
		return 0;
	}
	// Rows written since macOS 10.13 hold nanoseconds, older ones seconds.
	return (apple > qint64(0xFFFFFFFF))
		? (apple / 1'000'000 + kAppleEpochMs)
		: (apple * 1000 + kAppleEpochMs);
}

[[nodiscard]] qint64 AppleNanoseconds(qint64 unixMs) {
	return (unixMs - kAppleEpochMs) * 1'000'000;
}

[[nodiscard]] QString ExpandHome(const QString &path) {
	return path.startsWith(u"~/"_q)
		? (QDir::homePath() + path.mid(1))
		: path;
}

[[nodiscard]] QString ComparableText(const QString &text) {
	return ComparableSentText(text);
}

[[nodiscard]] QString MediaSuffix(const QString &mimeType, bool thumbnail) {
	if (thumbnail) {
		return u"png"_q;
	}
	const auto mime = QMimeDatabase().mimeTypeForName(mimeType);
	const auto suffix = mime.preferredSuffix();
	const auto safe = !suffix.isEmpty() && suffix.size() <= 12
		&& std::ranges::all_of(suffix, [](QChar ch) {
			const auto c = ch.unicode();
			return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
		});
	return safe ? suffix : u"bin"_q;
}

[[nodiscard]] std::unique_ptr<QTemporaryFile> MakeTemporary(
		const QString &suffix) {
	auto result = std::make_unique<QTemporaryFile>(QDir::temp().filePath(
		u"telegram-imessage-XXXXXX."_q + suffix));
	return result->open() ? std::move(result) : nullptr;
}

// Pulls the plain string out of an `attributedBody` typedstream without
// instantiating any archived classes: the string follows the first
// NSString or NSMutableString class reference as '+', a length and UTF-8.
[[nodiscard]] QString TypedStreamString(const QByteArray &bytes) {
	if (bytes.isEmpty() || bytes.size() > kAttributedBodyLimit) {
		return {};
	}
	auto marker = bytes.indexOf("NSString");
	const auto mutableMarker = bytes.indexOf("NSMutableString");
	if (marker < 0 || (mutableMarker >= 0 && mutableMarker < marker)) {
		marker = mutableMarker;
	}
	if (marker < 0) {
		return {};
	}
	const auto plus = bytes.indexOf('+', marker);
	if (plus < 0 || plus - marker > 24) {
		return {};
	}
	const auto data = reinterpret_cast<const uchar*>(bytes.constData());
	auto position = qsizetype(plus) + 1;
	const auto available = [&](qsizetype count) {
		return position + count <= bytes.size();
	};
	if (!available(1)) {
		return {};
	}
	auto length = qint64(data[position++]);
	if (length == 0x81) {
		if (!available(2)) {
			return {};
		}
		length = qint64(data[position]) | (qint64(data[position + 1]) << 8);
		position += 2;
	} else if (length == 0x82) {
		if (!available(4)) {
			return {};
		}
		length = qint64(data[position])
			| (qint64(data[position + 1]) << 8)
			| (qint64(data[position + 2]) << 16)
			| (qint64(data[position + 3]) << 24);
		position += 4;
	} else if (length >= 0x80) {
		return {};
	}
	if (length <= 0 || !available(length)) {
		return {};
	}
	return QString::fromUtf8(bytes.constData() + position, length);
}

[[nodiscard]] QJsonValue PlistJson(id value, int depth) {
	if (!value || depth > kPlistDepthLimit) {
		return QJsonValue();
	} else if ([value isKindOfClass:[NSString class]]) {
		return NS2QString((NSString*)value);
	} else if ([value isKindOfClass:[NSNumber class]]) {
		const auto number = (NSNumber*)value;
		if (CFGetTypeID((__bridge CFTypeRef)number) == CFBooleanGetTypeID()) {
			return bool(number.boolValue);
		}
		return number.doubleValue;
	} else if ([value isKindOfClass:[NSArray class]]) {
		auto result = QJsonArray();
		for (id entry in (NSArray*)value) {
			result.push_back(PlistJson(entry, depth + 1));
		}
		return result;
	} else if ([value isKindOfClass:[NSDictionary class]]) {
		auto result = QJsonObject();
		const auto dictionary = (NSDictionary*)value;
		for (id key in dictionary) {
			if ([key isKindOfClass:[NSString class]]) {
				result.insert(
					NS2QString((NSString*)key),
					PlistJson(dictionary[key], depth + 1));
			}
		}
		return result;
	}
	// NSKeyedArchiver references are CFKeyedArchiverUID objects, which
	// have no public accessor; their description ends in "{value = N}".
	const auto name = NS2QString(NSStringFromClass([value class]));
	if (name.contains(u"KeyedArchiverUID"_q)) {
		static const auto pattern = QRegularExpression(
			u"value\\s*=\\s*(\\d+)"_q);
		const auto match = pattern.match(NS2QString([value description]));
		if (match.hasMatch()) {
			return QJsonObject{ { u"UID"_q, match.captured(1).toInt() } };
		}
	}
	return QJsonValue();
}

[[nodiscard]] std::optional<QJsonObject> PlistObject(const QByteArray &bytes) {
	if (bytes.isEmpty() || bytes.size() > kPayloadLimit) {
		return std::nullopt;
	}
	@autoreleasepool {
		NSData *data = [NSData
			dataWithBytes:bytes.constData()
			length:NSUInteger(bytes.size())];
		NSError *error = nil;
		id parsed = [NSPropertyListSerialization
			propertyListWithData:data
			options:NSPropertyListImmutable
			format:nil
			error:&error];
		const auto result = PlistJson(parsed, 0);
		if (result.isObject()) {
			return result.toObject();
		}
	}
	return std::nullopt;
}

[[nodiscard]] QSize ImageSize(const QString &path) {
	auto result = QSize();
	@autoreleasepool {
		NSURL *url = [NSURL fileURLWithPath:Q2NSString(path)];
		const auto source = CGImageSourceCreateWithURL(
			(__bridge CFURLRef)url,
			nullptr);
		if (!source) {
			return result;
		}
		NSDictionary *options = @{ (id)kCGImageSourceShouldCache: @NO };
		const auto properties = CGImageSourceCopyPropertiesAtIndex(
			source,
			0,
			(__bridge CFDictionaryRef)options);
		CFRelease(source);
		if (!properties) {
			return result;
		}
		NSDictionary *values = (__bridge NSDictionary*)properties;
		auto width = [values[(id)kCGImagePropertyPixelWidth] intValue];
		auto height = [values[(id)kCGImagePropertyPixelHeight] intValue];
		const auto orientation = [values[(id)kCGImagePropertyOrientation] intValue];
		CFRelease(properties);
		if (orientation >= 5 && orientation <= 8) {
			std::swap(width, height);
		}
		if (width > 0 && height > 0) {
			result = QSize(width, height);
		}
	}
	return result;
}

class Statement final {
public:
	Statement(sqlite3 *database, const QByteArray &sql, bool &failed)
	: _failed(failed) {
		if (!database || sqlite3_prepare_v2(
				database,
				sql.constData(),
				int(sql.size()),
				&_statement,
				nullptr) != SQLITE_OK) {
			_statement = nullptr;
			_failed = true;
		}
	}
	Statement(const Statement &) = delete;
	Statement &operator=(const Statement &) = delete;
	~Statement() {
		sqlite3_finalize(_statement);
	}

	void bind(int index, qint64 value) {
		if (_statement) {
			sqlite3_bind_int64(_statement, index, value);
		}
	}
	void bind(int index, const QString &value) {
		if (_statement) {
			const auto utf8 = value.toUtf8();
			sqlite3_bind_text(
				_statement,
				index,
				utf8.constData(),
				int(utf8.size()),
				SQLITE_TRANSIENT);
		}
	}
	[[nodiscard]] bool next() {
		if (!_statement) {
			return false;
		}
		const auto result = sqlite3_step(_statement);
		if (result != SQLITE_ROW && result != SQLITE_DONE) {
			_failed = true;
		}
		return (result == SQLITE_ROW);
	}
	void reset() {
		if (_statement) {
			sqlite3_reset(_statement);
			sqlite3_clear_bindings(_statement);
		}
	}

	[[nodiscard]] qint64 integer(int column) const {
		return sqlite3_column_int64(_statement, column);
	}
	[[nodiscard]] QString text(int column) const {
		const auto data = sqlite3_column_text(_statement, column);
		return data
			? QString::fromUtf8(
				reinterpret_cast<const char*>(data),
				sqlite3_column_bytes(_statement, column))
			: QString();
	}
	[[nodiscard]] QByteArray blob(int column) const {
		const auto data = sqlite3_column_blob(_statement, column);
		return data
			? QByteArray(
				static_cast<const char*>(data),
				sqlite3_column_bytes(_statement, column))
			: QByteArray();
	}
	[[nodiscard]] qint64 integer(Column column) const {
		return integer(int(column));
	}
	[[nodiscard]] QString text(Column column) const {
		return text(int(column));
	}
	[[nodiscard]] QByteArray blob(Column column) const {
		return blob(int(column));
	}

private:
	sqlite3_stmt *_statement = nullptr;
	bool &_failed;

};

struct ChatInfo {
	QString guid;
	QString displayName;
	QString identifier;
	QStringList participants;
};

// Owned by the worker queue; never touched from another thread.
class Database final {
public:
	explicit Database(QString path) : _path(std::move(path)) {
	}
	~Database() {
		_participants.reset();
		_attachments.reset();
		if (_handle) {
			sqlite3_close_v2(_handle);
		}
	}

	[[nodiscard]] bool open() {
		if (_handle) {
			return true;
		}
		const auto path = _path.toUtf8();
		if (sqlite3_open_v2(
				path.constData(),
				&_handle,
				SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX,
				nullptr) != SQLITE_OK) {
			if (_handle) {
				sqlite3_close_v2(_handle);
				_handle = nullptr;
			}
			return false;
		}
		sqlite3_busy_timeout(_handle, kBusyTimeoutMs);
		const auto columns = tableColumns("message");
		if (columns.isEmpty()) {
			sqlite3_close_v2(_handle);
			_handle = nullptr;
			return false;
		}
		auto select = QStringList();
		for (const auto name : kMessageColumns) {
			const auto column = QString::fromLatin1(name);
			select.push_back(columns.contains(column.toLower())
				? (u"m."_q + column)
				: u"NULL"_q);
		}
		select.push_back(u"h.id"_q);
		_messageSelect = u"SELECT "_q + select.join(u", "_q);
		_messageColumns = columns;
		_chatColumns = tableColumns("chat");
		_attachmentColumns = tableColumns("attachment");
		return true;
	}

	[[nodiscard]] Error chats(
			qint64 offset,
			qint64 limit,
			QJsonObject &body) {
		_failed = false;
		const auto properties = chatColumn(u"properties"_q);
		auto chats = Statement(_handle, (u"SELECT ROWID, guid, "_q
			+ chatColumn(u"display_name"_q) + u", "_q
			+ chatColumn(u"chat_identifier"_q) + u", "_q
			+ chatColumn(u"style"_q) + u", "_q
			+ properties
			+ u" FROM chat ORDER BY ROWID LIMIT ? OFFSET ?"_q).toUtf8(), _failed);
		chats.bind(1, limit);
		chats.bind(2, offset);
		// One pass over the join table instead of a sorted lookup per chat:
		// SQLite returns message_id from the row that holds MAX().
		auto lastMessages = QHash<qint64, qint64>();
		auto last = Statement(_handle, "SELECT chat_id, message_id,"
			" MAX(message_date) FROM chat_message_join GROUP BY chat_id",
			_failed);
		while (last.next()) {
			lastMessages.insert(last.integer(0), last.integer(1));
		}
		// Unread incoming texts of the last weeks per chat; tapbacks,
		// group events, junk, unsent texts, chats Messages files under
		// unknown senders and anything older than the chat's own read
		// mark (synced from the other devices) don't count, as in Messages.
		const auto spam = u"IFNULL("_q + messageColumn(u"is_spam"_q) + u", 0)"_q;
		const auto system = u"IFNULL("_q
			+ messageColumn(u"is_system_message"_q) + u", 0)"_q;
		const auto service = u"IFNULL("_q
			+ messageColumn(u"is_service_message"_q) + u", 0)"_q;
		const auto retracted = u"IFNULL("_q
			+ messageColumn(u"date_retracted"_q) + u", 0)"_q;
		const auto finished = u"IFNULL("_q
			+ messageColumn(u"is_finished"_q) + u", 1)"_q;
		const auto readMark = u"IFNULL("_q
			+ chatAliasColumn(u"last_read_message_timestamp"_q) + u", 0)"_q;
		const auto unreadBase = QString(" FROM chat_message_join j"
			" JOIN message m ON m.ROWID = j.message_id"
			" JOIN chat c ON c.ROWID = j.chat_id"
			" WHERE m.is_from_me = 0 AND m.is_read = 0"
			" AND IFNULL(m.item_type, 0) = 0"
			" AND IFNULL(m.associated_message_type, 0) = 0"
			" AND j.message_date > ?");
		auto unread = QHash<qint64, int>();
		auto unreadQuery = Statement(_handle, (u"SELECT j.chat_id, COUNT(*)"_q
			+ unreadBase
			+ u" AND "_q + spam + u" = 0 AND "_q + system + u" = 0 AND "_q
			+ service + u" = 0 AND "_q + retracted + u" = 0 AND "_q
			+ finished + u" <> 0 AND j.message_date > "_q + readMark
			+ u" AND IFNULL("_q + chatAliasColumn(u"is_filtered"_q)
			+ u", 0) = 0 GROUP BY j.chat_id"_q).toUtf8(), _failed);
		const auto unreadSince = AppleNanoseconds(
			QDateTime::currentMSecsSinceEpoch() - kUnreadWindow);
		unreadQuery.bind(1, unreadSince);
		while (unreadQuery.next()) {
			unread.insert(unreadQuery.integer(0), int(unreadQuery.integer(1)));
		}
		reportUnread(unreadBase, unreadSince, unread, {
			spam, system, service, retracted, finished, readMark });
		auto message = messageStatement(u"WHERE m.ROWID = ?"_q);
		auto list = QJsonArray();
		while (chats.next()) {
			const auto rowId = chats.integer(0);
			auto chat = QJsonObject{
				{ u"guid"_q, chats.text(1) },
				{ u"displayName"_q, chats.text(2) },
				{ u"chatIdentifier"_q, chats.text(3) },
				{ u"style"_q, chats.integer(4) },
				{ u"participants"_q, participantsJson(rowId) },
				{ u"unreadCount"_q, unread.value(rowId) },
			};
			const auto photo = PlistObject(chats.blob(5)).value_or(QJsonObject())
				.value(u"groupPhotoGuid"_q).toString();
			if (!photo.isEmpty()) {
				chat.insert(u"properties"_q, QJsonArray{
					QJsonObject{ { u"groupPhotoGuid"_q, photo } },
				});
			}
			if (const auto lastId = lastMessages.value(rowId)) {
				message.reset();
				message.bind(1, lastId);
				if (message.next()) {
					chat.insert(
						u"lastMessage"_q,
						messageJson(message, false));
				}
			}
			list.push_back(chat);
		}
		auto total = Statement(_handle, "SELECT COUNT(*) FROM chat", _failed);
		const auto count = total.next() ? total.integer(0) : 0;
		if (_failed) {
			return Error::Server;
		}
		body = QJsonObject{
			{ u"data"_q, list },
			{ u"metadata"_q, QJsonObject{ { u"total"_q, count } } },
		};
		return Error::None;
	}

	[[nodiscard]] Error history(
			const QString &chatGuid,
			qint64 before,
			qint64 limit,
			QJsonObject &body) {
		_failed = false;
		// One chat row, so SQLite can walk the join table's
		// (chat_id, message_date) index backwards and stop at the limit
		// instead of sorting the whole chat.
		const auto tail = u"JOIN chat_message_join j ON j.message_id = m.ROWID "
			"WHERE j.chat_id = (SELECT ROWID FROM chat WHERE guid = ?)"_q
				+ (before > 0 ? u" AND j.message_date < ?"_q : QString())
				+ u" ORDER BY j.message_date DESC LIMIT ?"_q;
		logHistoryPlan(tail);
		auto query = messageStatement(tail);
		auto index = 1;
		query.bind(index++, chatGuid);
		if (before > 0) {
			query.bind(index++, AppleNanoseconds(before));
		}
		query.bind(index, limit);
		auto list = QJsonArray();
		while (query.next()) {
			list.push_back(messageJson(query, true));
		}
		if (_failed) {
			return Error::Server;
		}
		body = QJsonObject{ { u"data"_q, list } };
		return Error::None;
	}

	[[nodiscard]] Error inbox(const QJsonObject &payload, QJsonObject &body) {
		auto after = std::optional<qint64>();
		auto through = std::optional<qint64>();
		for (const auto &entry : payload.value(u"where"_q).toArray()) {
			const auto args = entry.toObject().value(u"args"_q).toObject();
			if (args.contains(u"startRowId"_q)) {
				after = args.value(u"startRowId"_q).toInteger();
			}
			if (args.contains(u"endRowId"_q)) {
				through = args.value(u"endRowId"_q).toInteger();
			}
		}
		const auto extended = !payload.value(u"with"_q).toArray().isEmpty();
		const auto offset = std::max(qint64(0), payload.value(u"offset"_q).toInteger());
		const auto limit = std::clamp(
			payload.value(u"limit"_q).toInteger(1),
			qint64(1),
			qint64(1000));
		auto where = QString(u"WHERE m.service = 'iMessage'"_q);
		if (after) {
			where += u" AND m.ROWID > ?"_q;
		}
		if (through) {
			where += u" AND m.ROWID <= ?"_q;
		}
		_failed = false;
		const auto bindRange = [&](Statement &statement) {
			auto index = 1;
			if (after) {
				statement.bind(index++, *after);
			}
			if (through) {
				statement.bind(index++, *through);
			}
			return index;
		};
		auto query = messageStatement(
			where + u" ORDER BY m.date DESC LIMIT ? OFFSET ?"_q);
		const auto index = bindRange(query);
		query.bind(index, limit);
		query.bind(index + 1, offset);
		auto list = QJsonArray();
		while (query.next()) {
			auto message = messageJson(query, extended);
			message.insert(u"originalROWID"_q, query.integer(Column::RowId));
			if (extended) {
				message.insert(
					u"chats"_q,
					messageChatsJson(query.integer(Column::RowId)));
			}
			list.push_back(message);
		}
		auto result = QJsonObject{ { u"data"_q, list } };
		if (after) {
			auto total = Statement(
				_handle,
				(u"SELECT COUNT(*) FROM message m "_q + where).toUtf8(),
				_failed);
			bindRange(total);
			if (total.next()) {
				result.insert(u"metadata"_q, QJsonObject{
					{ u"total"_q, total.integer(0) },
				});
			}
		}
		if (_failed) {
			return Error::Server;
		}
		body = std::move(result);
		return Error::None;
	}

	[[nodiscard]] std::optional<std::pair<QString, qint64>> attachmentFile(
			const QString &guid) {
		_failed = false;
		auto query = Statement(_handle, "SELECT filename, "
			+ attachmentColumn(u"total_bytes"_q).toUtf8()
			+ " FROM attachment WHERE guid = ? LIMIT 1", _failed);
		query.bind(1, guid);
		if (!query.next()) {
			return std::nullopt;
		}
		const auto path = ExpandHome(query.text(0));
		if (path.isEmpty()) {
			return std::nullopt;
		}
		return std::make_pair(path, query.integer(1));
	}

	[[nodiscard]] QString groupPhotoGuid(const QString &chatGuid) {
		const auto properties = chatColumn(u"properties"_q);
		_failed = false;
		auto query = Statement(_handle, (u"SELECT "_q + properties
			+ u" FROM chat WHERE guid = ?"_q).toUtf8(), _failed);
		query.bind(1, chatGuid);
		while (query.next()) {
			const auto guid = PlistObject(query.blob(0)).value_or(QJsonObject())
				.value(u"groupPhotoGuid"_q).toString();
			if (!guid.isEmpty()) {
				return guid;
			}
		}
		return {};
	}

	[[nodiscard]] qint64 lastMessageRowId() {
		_failed = false;
		auto query = Statement(
			_handle,
			"SELECT IFNULL(MAX(ROWID), 0) FROM message",
			_failed);
		return (query.next() && !_failed) ? query.integer(0) : -1;
	}

	// The first message this Mac sent to one of the chats after the
	// message `after`, if it carries this text.
	[[nodiscard]] std::optional<QJsonObject> sentMessage(
			const QStringList &chatGuids,
			qint64 after,
			const QString &text,
			int *unmatched = nullptr) {
		_failed = false;
		auto placeholders = QStringList();
		for (auto i = 0; i != chatGuids.size(); ++i) {
			placeholders.push_back(u"?"_q);
		}
		auto query = messageStatement(
			u"JOIN chat_message_join j ON j.message_id = m.ROWID "_q
			+ u"JOIN chat c ON c.ROWID = j.chat_id "_q
			+ u"WHERE m.ROWID > ? AND m.is_from_me = 1 AND c.guid IN ("_q
			+ placeholders.join(u", "_q)
			+ u") ORDER BY m.ROWID"_q);
		query.bind(1, after);
		for (auto i = 0; i != chatGuids.size(); ++i) {
			query.bind(i + 2, chatGuids[i]);
		}
		const auto wanted = ComparableText(text);
		auto skipped = 0;
		while (query.next()) {
			auto message = messageJson(query, false);
			if (ComparableText(message.value(u"text"_q).toString()) == wanted) {
				return message;
			}
			++skipped;
		}
		if (unmatched) {
			*unmatched = skipped;
		}
		return std::nullopt;
	}

	// The first message this Mac sent to one of the chats after the
	// message `after` that carries a file of this name.
	[[nodiscard]] std::optional<QJsonObject> sentAttachment(
			const QStringList &chatGuids,
			qint64 after,
			const QString &name) {
		_failed = false;
		auto placeholders = QStringList();
		for (auto i = 0; i != chatGuids.size(); ++i) {
			placeholders.push_back(u"?"_q);
		}
		auto query = messageStatement(
			u"JOIN chat_message_join j ON j.message_id = m.ROWID "_q
			+ u"JOIN chat c ON c.ROWID = j.chat_id "_q
			+ u"JOIN message_attachment_join x ON x.message_id = m.ROWID "_q
			+ u"JOIN attachment a ON a.ROWID = x.attachment_id "_q
			+ u"WHERE m.ROWID > ? AND m.is_from_me = 1 AND c.guid IN ("_q
			+ placeholders.join(u", "_q)
			+ u") AND (a.transfer_name = ? OR a.filename LIKE ?) "_q
			+ u"ORDER BY m.ROWID LIMIT 1"_q);
		query.bind(1, after);
		auto index = 2;
		for (const auto &guid : chatGuids) {
			query.bind(index++, guid);
		}
		query.bind(index++, name);
		query.bind(index++, u"%/"_q + name);
		if (query.next()) {
			return messageJson(query, true);
		}
		return std::nullopt;
	}

	struct MacTarget {
		qint64 chatRowId = 0;
		QString chatGuid;
		QString messageGuid;
	};

	// The iMessage message to act on and its chat, as Messages knows them.
	[[nodiscard]] std::optional<MacTarget> macTarget(
			const QStringList &chatGuids,
			const QString &messageGuid) {
		_failed = false;
		auto query = Statement(_handle, "SELECT DISTINCT c.ROWID, c.guid, m.guid"
			" FROM message m"
			" JOIN chat_message_join j ON j.message_id = m.ROWID"
			" JOIN chat c ON c.ROWID = j.chat_id"
			" WHERE m.guid = ? COLLATE NOCASE AND m.service = 'iMessage'"
			" AND c.guid IN (?, ?)", _failed);
		query.bind(1, messageGuid);
		query.bind(2, chatGuids.value(0));
		query.bind(3, chatGuids.value(1));
		auto found = std::vector<MacTarget>();
		while (query.next()) {
			found.push_back({
				.chatRowId = query.integer(0),
				.chatGuid = query.text(1),
				.messageGuid = query.text(2),
			});
		}
		const auto exact = std::ranges::find(
			found,
			chatGuids.value(0),
			&MacTarget::chatGuid);
		if (exact != found.end()) {
			return *exact;
		}
		return (found.size() == 1)
			? std::make_optional(found.front())
			: std::nullopt;
	}

	// The GUID of the reply or tapback this Mac sent on the target after
	// the message `after`, once Messages marks it sent.
	[[nodiscard]] QString macReceipt(
			const MacTarget &target,
			qint64 after,
			bool reply,
			const QString &text,
			int tapback) {
		_failed = false;
		const auto association = reply
			? "m.thread_originator_guid"
			: "m.associated_message_guid";
		auto query = Statement(_handle, QByteArray()
			+ "SELECT m.guid, m.text, m.attributedBody,"
			" m.associated_message_type, m.is_sent, m.is_delivered, m.error"
			" FROM message m"
			" JOIN chat_message_join j ON j.message_id = m.ROWID"
			" WHERE j.chat_id = ? AND m.ROWID > ? AND m.is_from_me = 1"
			" AND m.service = 'iMessage' AND " + association
			+ " COLLATE NOCASE IN (?, ?, ?) ORDER BY m.ROWID", _failed);
		query.bind(1, target.chatRowId);
		query.bind(2, after);
		query.bind(3, target.messageGuid);
		query.bind(4, u"p:0/"_q + target.messageGuid);
		query.bind(5, u"bp:"_q + target.messageGuid);
		const auto wanted = ComparableText(text);
		while (query.next()) {
			const auto sent = !query.integer(6)
				&& (query.integer(4) || query.integer(5));
			if (!sent) {
				continue;
			} else if (reply) {
				auto body = query.text(1);
				if (body.isEmpty()) {
					body = TypedStreamString(query.blob(2));
				}
				if (ComparableText(body) != wanted) {
					continue;
				}
			} else if (query.integer(3) != tapback) {
				continue;
			}
			return query.text(0).toUpper();
		}
		return {};
	}

private:
	// Logs once how SQLite reads a chat's history: index names only.
	void logHistoryPlan(const QString &tail) {
		if (_historyPlanLogged) {
			return;
		}
		_historyPlanLogged = true;
		auto ignored = false;
		auto plan = Statement(_handle, (u"EXPLAIN QUERY PLAN "_q
			+ _messageSelect
			+ u" FROM message m LEFT JOIN handle h ON h.ROWID = m.handle_id "_q
			+ tail).toUtf8(), ignored);
		plan.bind(1, QString());
		plan.bind(2, qint64(1));
		auto steps = QStringList();
		while (plan.next()) {
			steps.push_back(plan.text(3));
		}
		LOG(("BlueBubbles: history query plan: %1").arg(steps.join(u"; "_q)));
	}

	// Says, once per change, why the unread messages of each chat count
	// or not: chat row ids and numbers only, never names or texts.
	void reportUnread(
			const QString &base,
			qint64 since,
			const QHash<qint64, int> &counted,
			const std::array<QString, 6> &checks) {
		const auto &[spam, system, service, retracted, finished, readMark]
			= checks;
		auto ignored = false;
		auto query = Statement(_handle, (u"SELECT j.chat_id, COUNT(*), "_q
			+ u"SUM("_q + spam + u" <> 0), SUM("_q + system + u" <> 0), "_q
			+ u"SUM("_q + service + u" <> 0), SUM("_q + retracted + u" <> 0), "_q
			+ u"SUM("_q + finished + u" = 0), "_q
			+ u"SUM(j.message_date <= "_q + readMark + u"), "_q
			+ u"c.style, IFNULL("_q + chatAliasColumn(u"is_filtered"_q)
			+ u", -1), IFNULL("_q + chatAliasColumn(u"is_archived"_q)
			+ u", -1), ("_q + readMark + u" > 0)"_q
			+ base + u" GROUP BY j.chat_id"_q).toUtf8(), ignored);
		query.bind(1, since);
		auto lines = QStringList();
		while (query.next()) {
			const auto chat = query.integer(0);
			lines.push_back(u"chat %1: %2 unread, %3 counted (spam %4, "
				"system %5, service %6, unsent %7, unfinished %8, "
				"before the read mark %9; style %10, filtered %11, "
				"archived %12, read mark %13)"_q
				.arg(chat)
				.arg(query.integer(1))
				.arg(counted.value(chat))
				.arg(query.integer(2))
				.arg(query.integer(3))
				.arg(query.integer(4))
				.arg(query.integer(5))
				.arg(query.integer(6))
				.arg(query.integer(7))
				.arg(query.integer(8))
				.arg(query.integer(9))
				.arg(query.integer(10))
				.arg(query.integer(11) ? u"set"_q : u"none"_q));
		}
		auto report = lines.join(u"; "_q);
		if (report != _lastUnreadReport) {
			_lastUnreadReport = report;
			LOG(("BlueBubbles: unread check, %1 chats with unread messages%2"
				).arg(lines.size()
				).arg(lines.isEmpty() ? QString() : (u": "_q + report)));
		}
	}

	[[nodiscard]] QSet<QString> tableColumns(const char *table) {
		auto result = QSet<QString>();
		auto ignored = false;
		auto query = Statement(
			_handle,
			QByteArray("PRAGMA table_info(") + table + ')',
			ignored);
		while (query.next()) {
			result.insert(query.text(1).toLower());
		}
		return result;
	}

	[[nodiscard]] QString chatColumn(const QString &name) const {
		return _chatColumns.contains(name) ? name : u"NULL"_q;
	}

	[[nodiscard]] QString chatAliasColumn(const QString &name) const {
		return _chatColumns.contains(name) ? (u"c."_q + name) : u"NULL"_q;
	}

	[[nodiscard]] QString messageColumn(const QString &name) const {
		return _messageColumns.contains(name) ? (u"m."_q + name) : u"NULL"_q;
	}

	[[nodiscard]] QString attachmentColumn(const QString &name) const {
		return _attachmentColumns.contains(name) ? name : u"NULL"_q;
	}

	[[nodiscard]] Statement messageStatement(const QString &tail) {
		return Statement(_handle, (_messageSelect
			+ u" FROM message m LEFT JOIN handle h ON h.ROWID = m.handle_id "_q
			+ tail).toUtf8(), _failed);
	}

	[[nodiscard]] QJsonArray participantsJson(qint64 chatId) {
		if (!_participants) {
			_participants.emplace(_handle, "SELECT h.id FROM chat_handle_join j"
				" JOIN handle h ON h.ROWID = j.handle_id WHERE j.chat_id = ?",
				_failed);
		}
		auto &query = *_participants;
		query.reset();
		query.bind(1, chatId);
		auto result = QJsonArray();
		while (query.next()) {
			const auto address = query.text(0);
			if (!address.isEmpty()) {
				result.push_back(QJsonObject{ { u"address"_q, address } });
			}
		}
		return result;
	}

	[[nodiscard]] QJsonArray messageChatsJson(qint64 messageId) {
		auto query = Statement(_handle, (u"SELECT c.ROWID, c.guid, "_q
			+ chatColumn(u"display_name"_q).replace(u"display_name"_q, u"c.display_name"_q) + u", "_q
			+ chatColumn(u"chat_identifier"_q).replace(u"chat_identifier"_q, u"c.chat_identifier"_q) + u", "_q
			+ u"IFNULL("_q + chatAliasColumn(u"is_filtered"_q) + u", 0)"_q
			+ u" FROM chat c JOIN chat_message_join j ON j.chat_id = c.ROWID"
			" WHERE j.message_id = ?"_q).toUtf8(), _failed);
		query.bind(1, messageId);
		auto result = QJsonArray();
		while (query.next()) {
			result.push_back(QJsonObject{
				{ u"guid"_q, query.text(1) },
				{ u"displayName"_q, query.text(2) },
				{ u"chatIdentifier"_q, query.text(3) },
				// Messages files the chat under unknown senders or junk.
				{ u"isFiltered"_q, query.integer(4) != 0 },
				{ u"participants"_q, participantsJson(query.integer(0)) },
			});
		}
		return result;
	}

	[[nodiscard]] QJsonArray attachmentsJson(qint64 messageId) {
		if (!_attachments) {
			_attachments.emplace(_handle, (u"SELECT a.guid, a.filename, "_q
				+ attachmentColumn(u"mime_type"_q).replace(u"mime_type"_q, u"a.mime_type"_q) + u", "_q
				+ attachmentColumn(u"transfer_name"_q).replace(u"transfer_name"_q, u"a.transfer_name"_q) + u", "_q
				+ attachmentColumn(u"total_bytes"_q).replace(u"total_bytes"_q, u"a.total_bytes"_q) + u", "_q
				+ attachmentColumn(u"hide_attachment"_q).replace(u"hide_attachment"_q, u"a.hide_attachment"_q)
				+ u" FROM attachment a JOIN message_attachment_join j"
				" ON j.attachment_id = a.ROWID WHERE j.message_id = ?"
				" ORDER BY a.ROWID"_q).toUtf8(), _failed);
		}
		auto &query = *_attachments;
		query.reset();
		query.bind(1, messageId);
		auto result = QJsonArray();
		while (query.next()) {
			const auto guid = query.text(0);
			const auto path = ExpandHome(query.text(1));
			auto name = query.text(3);
			if (name.isEmpty()) {
				name = QFileInfo(path).fileName();
			}
			auto mimeType = query.text(2);
			auto attachment = QJsonObject{
				{ u"guid"_q, guid },
				{ u"transferName"_q, name },
				{ u"mimeType"_q, mimeType },
				{ u"totalBytes"_q, query.integer(4) },
				{ u"hideAttachment"_q, query.integer(5) != 0 },
			};
			if (mimeType.startsWith(u"image/"_q) && !path.isEmpty()) {
				const auto i = _imageSizes.constFind(guid);
				const auto size = (i != _imageSizes.cend())
					? *i
					: ImageSize(path);
				if (i == _imageSizes.cend() && !size.isEmpty()) {
					_imageSizes.insert(guid, size);
				}
				if (!size.isEmpty()) {
					attachment.insert(u"width"_q, size.width());
					attachment.insert(u"height"_q, size.height());
				}
			}
			result.push_back(attachment);
		}
		return result;
	}

	[[nodiscard]] QJsonObject messageJson(
			const Statement &row,
			bool extended) {
		const auto rowId = row.integer(Column::RowId);
		auto text = row.text(Column::Text);
		auto result = QJsonObject{
			{ u"guid"_q, row.text(Column::Guid) },
			{ u"handleId"_q, row.integer(Column::HandleId) },
			{ u"handle"_q, QJsonObject{
				{ u"address"_q, row.text(Column::HandleAddress) },
				{ u"originalROWID"_q, row.integer(Column::HandleId) },
			} },
			{ u"dateCreated"_q, UnixMs(row.integer(Column::Date)) },
			{ u"dateDelivered"_q, UnixMs(row.integer(Column::DateDelivered)) },
			{ u"dateRead"_q, UnixMs(row.integer(Column::DateRead)) },
			{ u"dateRetracted"_q, UnixMs(row.integer(Column::DateRetracted)) },
			{ u"isFromMe"_q, row.integer(Column::IsFromMe) != 0 },
			{ u"isSystemMessage"_q, row.integer(Column::IsSystemMessage) != 0 },
			{ u"isServiceMessage"_q, row.integer(Column::IsServiceMessage) != 0 },
			{ u"isSpam"_q, row.integer(Column::IsSpam) != 0 },
			{ u"threadOriginatorGuid"_q, row.text(Column::ThreadOriginatorGuid) },
		};
		if (text.isEmpty()) {
			// Since macOS 13 the text often lives only in attributedBody.
			const auto decoded = TypedStreamString(
				row.blob(Column::AttributedBody));
			if (!decoded.isEmpty()) {
				text = decoded;
				result.insert(u"attributedBody"_q, QJsonArray{
					QJsonObject{ { u"string"_q, decoded } },
				});
			}
		}
		result.insert(u"text"_q, text);
		if (const auto type = row.integer(Column::AssociatedMessageType)) {
			result.insert(u"associatedMessageType"_q, type);
			result.insert(
				u"associatedMessageGuid"_q,
				row.text(Column::AssociatedMessageGuid));
			const auto emoji = row.text(Column::AssociatedMessageEmoji);
			if (!emoji.isEmpty()) {
				result.insert(u"associatedMessageEmoji"_q, emoji);
			}
		}
		if (!extended) {
			return result;
		}
		const auto payload = row.blob(Column::PayloadData);
		if (!payload.isEmpty()) {
			result.insert(u"hasPayloadData"_q, true);
			if (const auto archive = PlistObject(payload)) {
				result.insert(u"payloadData"_q, QJsonArray{ *archive });
			}
		}
		result.insert(u"attachments"_q, attachmentsJson(rowId));
		return result;
	}

	const QString _path;
	sqlite3 *_handle = nullptr;
	QString _messageSelect;
	QSet<QString> _messageColumns;
	QSet<QString> _chatColumns;
	QString _lastUnreadReport;
	bool _historyPlanLogged = false;
	QSet<QString> _attachmentColumns;
	std::optional<Statement> _participants;
	std::optional<Statement> _attachments;
	QHash<QString, QSize> _imageSizes;
	bool _failed = false;

};

struct Worker {
	explicit Worker(QString path) : database(std::move(path)) {
	}

	Database database;
};

[[nodiscard]] QString ChatGuidFromHistoryPath(const QString &path) {
	static const auto pattern = QRegularExpression(
		u"\\A/chat/([^/]+)/message\\z"_q);
	const auto match = pattern.match(path);
	return match.hasMatch()
		? QUrl::fromPercentEncoding(match.captured(1).toLatin1())
		: QString();
}

[[nodiscard]] QJsonObject ContactJson(CNContact *contact) {
	auto phones = QJsonArray();
	for (CNLabeledValue<CNPhoneNumber*> *entry in contact.phoneNumbers) {
		phones.push_back(QJsonObject{
			{ u"address"_q, NS2QString(entry.value.stringValue) },
		});
	}
	auto emails = QJsonArray();
	for (CNLabeledValue<NSString*> *entry in contact.emailAddresses) {
		emails.push_back(QJsonObject{
			{ u"address"_q, NS2QString(entry.value) },
		});
	}
	auto name = NS2QString([CNContactFormatter
		stringFromContact:contact
		style:CNContactFormatterStyleFullName]);
	if (name.trimmed().isEmpty()) {
		name = NS2QString(contact.organizationName);
	}
	auto result = QJsonObject{
		{ u"id"_q, NS2QString(contact.identifier) },
		{ u"sourceType"_q, u"local"_q },
		{ u"displayName"_q, name },
		{ u"firstName"_q, NS2QString(contact.givenName) },
		{ u"lastName"_q, NS2QString(contact.familyName) },
		{ u"nickname"_q, NS2QString(contact.nickname) },
		{ u"phoneNumbers"_q, phones },
		{ u"emails"_q, emails },
	};
	if (NSData *avatar = contact.thumbnailImageData) {
		const auto bytes = QByteArray::fromRawData(
			static_cast<const char*>(avatar.bytes),
			qsizetype(avatar.length));
		result.insert(u"avatar"_q, QString::fromLatin1(bytes.toBase64()));
	}
	return result;
}

[[nodiscard]] bool ContactsAuthorized(CNAuthorizationStatus status) {
	// CNAuthorizationStatusLimited (4) is also a usable grant.
	return (status == CNAuthorizationStatusAuthorized) || (int(status) == 4);
}

// The part of an address both sides are matched on: the whole address
// for an email, the last digits for a phone number.
[[nodiscard]] QString ContactMatchKey(const QString &address) {
	const auto trimmed = address.trimmed();
	if (trimmed.contains(u'@')) {
		return u"a:"_q + trimmed.toLower();
	}
	auto digits = QString();
	for (const auto ch : trimmed) {
		const auto digit = ch.digitValue();
		if (digit >= 0) {
			digits.append(QChar(ushort(u'0' + digit)));
		}
	}
	return (digits.size() < 3)
		? QString()
		: (u"p:"_q + digits.right(kPhoneMatchDigits));
}

struct ContactsLookup {
	QJsonObject body;
	Error error = Error::None;
	const char *status = "";
	int matched = 0;
};

// Runs off the main thread: the first call may wait for the user to
// answer the Contacts permission prompt.
//
// Walks the whole address book instead of asking Contacts to match each
// number: its matching misses numbers saved without a country code or
// with formatting marks, and Workspace scores the candidates anyway.
[[nodiscard]] ContactsLookup QueryContacts(const QStringList &addresses) {
	auto result = ContactsLookup();
	@autoreleasepool {
		NSBundle *bundle = [NSBundle mainBundle];
		if (![bundle objectForInfoDictionaryKey:@"NSContactsUsageDescription"]) {
			// Asking without a usage description terminates the process.
			result.error = Error::Unauthorized;
			result.status = "unavailable (no usage description)";
			return result;
		}
		CNContactStore *store = [[[CNContactStore alloc] init] autorelease];
		auto status = [CNContactStore
			authorizationStatusForEntityType:CNEntityTypeContacts];
		if (status == CNAuthorizationStatusNotDetermined) {
			const auto semaphore = dispatch_semaphore_create(0);
			__block auto granted = false;
			[store requestAccessForEntityType:CNEntityTypeContacts
				completionHandler:^(BOOL allowed, NSError *) {
					granted = allowed;
					dispatch_semaphore_signal(semaphore);
				}];
			const auto timeout = dispatch_time(
				DISPATCH_TIME_NOW,
				int64_t(kContactsPromptTimeout) * NSEC_PER_SEC);
			const auto answered = !dispatch_semaphore_wait(semaphore, timeout);
			dispatch_release(semaphore);
			if (!answered || !granted) {
				result.error = Error::Unauthorized;
				result.status = answered
					? "access denied at the prompt"
					: "access prompt unanswered";
				return result;
			}
			status = [CNContactStore
				authorizationStatusForEntityType:CNEntityTypeContacts];
		}
		if (!ContactsAuthorized(status)) {
			result.error = Error::Unauthorized;
			result.status = (status == CNAuthorizationStatusRestricted)
				? "access restricted"
				: "access denied";
			return result;
		}
		auto wanted = QSet<QString>();
		for (const auto &address : addresses) {
			const auto key = ContactMatchKey(address);
			if (!key.isEmpty()) {
				wanted.insert(key);
			}
		}
		NSArray *keys = @[
			CNContactIdentifierKey,
			CNContactGivenNameKey,
			CNContactFamilyNameKey,
			CNContactNicknameKey,
			CNContactOrganizationNameKey,
			CNContactPhoneNumbersKey,
			CNContactEmailAddressesKey,
			CNContactThumbnailImageDataKey,
			[CNContactFormatter
				descriptorForRequiredKeysForStyle:CNContactFormatterStyleFullName],
		];
		CNContactFetchRequest *request = [[[CNContactFetchRequest alloc]
			initWithKeysToFetch:keys] autorelease];
		auto list = QJsonArray();
		const auto wantedRaw = &wanted;
		const auto listRaw = &list;
		NSError *error = nil;
		const auto enumerated = [store
			enumerateContactsWithFetchRequest:request
			error:&error
			usingBlock:^(CNContact *contact, BOOL *stop) {
				@autoreleasepool {
					auto found = false;
					for (CNLabeledValue<CNPhoneNumber*> *entry
							in contact.phoneNumbers) {
						if (wantedRaw->contains(ContactMatchKey(
								NS2QString(entry.value.stringValue)))) {
							found = true;
							break;
						}
					}
					if (!found) {
						for (CNLabeledValue<NSString*> *entry
								in contact.emailAddresses) {
							if (wantedRaw->contains(
									ContactMatchKey(NS2QString(entry.value)))) {
								found = true;
								break;
							}
						}
					}
					if (found) {
						listRaw->push_back(ContactJson(contact));
						if (listRaw->size() >= kContactsMatchLimit) {
							*stop = YES;
						}
					}
				}
			}];
		if (!enumerated) {
			result.error = Error::Server;
			result.status = "address book unreadable";
			return result;
		}
		result.matched = int(list.size());
		result.body = QJsonObject{ { u"data"_q, list } };
		result.status = (status == CNAuthorizationStatusAuthorized)
			? "available"
			: "available with limited access";
	}
	return result;
}

// Runs osascript on the calling thread and waits for it.
[[nodiscard]] Error RunSendScript(
		const char *script,
		const QString &first,
		const QStringList &chatGuids,
		int &scriptError) {
	auto arguments = QStringList{ u"-"_q, u"t:"_q + first };
	for (const auto &guid : chatGuids) {
		arguments.push_back(u"c:"_q + guid);
	}
	auto process = QProcess();
	process.setStandardOutputFile(QProcess::nullDevice());
	process.start(kOsascript, arguments);
	if (!process.waitForStarted(kSendStartTimeout)) {
		return Error::Server;
	}
	process.write(script);
	process.closeWriteChannel();
	if (!process.waitForFinished(kSendScriptTimeout)) {
		process.kill();
		process.waitForFinished();
		return Error::SendUnconfirmed;
	} else if (process.exitStatus() != QProcess::NormalExit) {
		return Error::SendUnconfirmed;
	} else if (process.exitCode() == 0) {
		return Error::None;
	}
	// osascript ends its message with the AppleScript error number.
	static const auto kNumber = QRegularExpression(u"\\((-?\\d+)\\)\\s*$"_q);
	const auto match = kNumber.match(
		QString::fromUtf8(process.readAllStandardError()));
	scriptError = match.hasMatch() ? match.captured(1).toInt() : 0;
	switch (scriptError) {
	case -1743: // Not authorized to send Apple events.
	case -1744: // The user must consent first.
		return Error::MessagesAccess;
	case -1712: // The Apple event timed out; Messages may still send it.
		return Error::SendUnconfirmed;
	}
	return Error::Server;
}

// The chat as stored, and the same chat under the other service prefix,
// which Messages may know it by.
[[nodiscard]] QStringList SendChatGuids(const QString &guid) {
	static const auto kGuid = QRegularExpression(
		u"^(iMessage|any);([-+]);([^;\\x00-\\x1f\\x7f]{1,512})$"_q);
	const auto match = kGuid.match(guid);
	if (!match.hasMatch()) {
		return {};
	}
	const auto other = (match.captured(1) == u"any"_q)
		? u"iMessage"_q
		: u"any"_q;
	return {
		guid,
		other + u';' + match.captured(2) + u';' + match.captured(3),
	};
}

[[nodiscard]] std::unique_ptr<QTemporaryFile> CopyAttachment(
		const QString &path,
		const QString &mimeType,
		int imageWidth) {
	const auto thumbnail = imageWidth > 0
		&& mimeType.startsWith(u"image/"_q)
		&& mimeType != u"image/gif"_q;
	auto result = MakeTemporary(MediaSuffix(mimeType, thumbnail));
	if (!result) {
		return nullptr;
	}
	if (thumbnail) {
		auto reader = QImageReader(path);
		reader.setAutoTransform(true);
		const auto width = std::min(imageWidth, kThumbnailMaxWidth);
		const auto size = reader.size();
		if (size.isValid() && size.width() > width) {
			reader.setScaledSize(size.scaled(
				width,
				std::numeric_limits<int>::max(),
				Qt::KeepAspectRatio));
		}
		const auto image = reader.read();
		if (image.isNull() || !image.save(result.get(), "PNG")) {
			return nullptr;
		}
	} else {
		auto source = QFile(path);
		if (!source.open(QIODevice::ReadOnly)
			|| source.size() > kAttachmentSizeLimit) {
			return nullptr;
		}
		while (!source.atEnd()) {
			const auto chunk = source.read(kCopyChunkSize);
			if (chunk.isEmpty() || result->write(chunk) != chunk.size()) {
				return nullptr;
			}
		}
	}
	if (!result->flush()) {
		return nullptr;
	}
	result->close();
	return result;
}

// Copies the file into the folder Messages sends it from and drops the
// copies left from earlier sends.
[[nodiscard]] QString StageAttachment(
		const QString &source,
		const QString &name) {
	const auto root = QDir::homePath() + kAttachmentStaging;
	const auto now = QDateTime::currentDateTime();
	for (const auto &entry : QDir(root).entryInfoList(
			QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
		if (entry.lastModified().secsTo(now) > kStagingLifetime) {
			QDir(entry.absoluteFilePath()).removeRecursively();
		}
	}
	const auto folder = root
		+ u'/'
		+ QUuid::createUuid().toString(QUuid::WithoutBraces);
	if (!QDir().mkpath(folder)) {
		return {};
	}
	const auto target = folder + u'/' + name;
	if (!QFile::copy(source, target)) {
		QDir(folder).removeRecursively();
		return {};
	}
	return target;
}

[[nodiscard]] int TapbackCode(const QString &key) {
	static const auto codes = std::array{
		u"heart"_q,
		u"like"_q,
		u"dislike"_q,
		u"laugh"_q,
		u"emphasize"_q,
		u"question"_q,
	};
	const auto i = std::ranges::find(codes, key);
	return (i == codes.end()) ? 0 : int(2000 + (i - codes.begin()));
}

[[nodiscard]] bool MentionsAccess(const QString &output) {
	const auto lower = output.toLower();
	for (const auto word : {
			"accessibility",
			"not authorized",
			"not permitted",
			"not trusted",
			"permission",
			"-1743",
	}) {
		if (lower.contains(QLatin1String(word))) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] QString LastLine(const QString &output) {
	const auto lines = output.split(u'\n', Qt::SkipEmptyParts);
	for (auto i = lines.size(); i != 0; --i) {
		const auto line = lines[i - 1].trimmed();
		if (!line.isEmpty()) {
			return line.left(300);
		}
	}
	return {};
}

using Alive = std::weak_ptr<bool>;

// Delivers a worker result on the main thread while the store lives.
template <typename Callback>
void Post(const Alive &alive, Callback &&callback) {
	crl::on_main([
			alive,
			callback = std::forward<Callback>(callback)]() mutable {
		if (alive.lock()) {
			callback();
		}
	});
}

} // namespace

struct LocalStore::Private {
	QString path;
	std::shared_ptr<Worker> worker;
	crl::queue queue;
	// Chat histories read on their own connection, so opening a chat
	// never waits behind a chat list refresh.
	std::shared_ptr<Worker> historyWorker;
	crl::queue historyQueue;
	std::shared_ptr<bool> alive = std::make_shared<bool>(true);
	QFileSystemWatcher watcher;
	base::Timer debounce;
	rpl::event_stream<> changes;
	id contactsObserver = nil;
	base::Timer contactsDebounce;
	rpl::event_stream<> contactsChanges;

	~Private() {
		if (contactsObserver) {
			[[NSNotificationCenter defaultCenter] removeObserver:contactsObserver];
			[contactsObserver release];
		}
	}

	void watch() {
		const auto directory = QFileInfo(path).absolutePath();
		auto paths = QStringList();
		for (const auto &candidate : {
				directory,
				path,
				path + u"-wal"_q,
		}) {
			if (QFileInfo::exists(candidate)
				&& !watcher.files().contains(candidate)
				&& !watcher.directories().contains(candidate)) {
				paths.push_back(candidate);
			}
		}
		if (!paths.isEmpty()) {
			watcher.addPaths(paths);
		}
	}

};

QString LocalStore::DatabasePath() {
	// A sample database instead of the real one, for screenshots and demos:
	// see mac-build/demo.
	const auto sample = qEnvironmentVariable("TDESKTOP_IMESSAGE_DB");
	if (!sample.isEmpty() && QFileInfo::exists(sample)) {
		return sample;
	}
	return QDir::homePath() + u"/Library/Messages/chat.db"_q;
}

QString LocalStore::MacCliPath() {
	const auto path = QDir::homePath() + kMacCli;
	const auto info = QFileInfo(path);
	return (info.isFile() && info.isExecutable()) ? path : QString();
}

std::unique_ptr<LocalStore> LocalStore::Open() {
	const auto path = DatabasePath();
	if (!QFileInfo::exists(path)) {
		return nullptr;
	}
	auto probe = Database(path);
	if (!probe.open()) {
		LOG(("BlueBubbles: the local Messages database is not readable, "
			"grant Telegram Full Disk Access to read iMessage directly."));
		return nullptr;
	}
	auto d = std::make_unique<Private>();
	d->path = path;
	d->worker = std::make_shared<Worker>(path);
	d->historyWorker = std::make_shared<Worker>(path);
	const auto raw = d.get();
	d->debounce.setCallback([=] {
		raw->changes.fire({});
	});
	QObject::connect(&d->watcher, &QFileSystemWatcher::fileChanged, [=] {
		raw->watch();
		if (!raw->debounce.isActive()) {
			raw->debounce.callOnce(kChangeDebounce);
		}
	});
	QObject::connect(&d->watcher, &QFileSystemWatcher::directoryChanged, [=] {
		raw->watch();
		if (!raw->debounce.isActive()) {
			raw->debounce.callOnce(kChangeDebounce);
		}
	});
	d->watch();
	d->contactsDebounce.setCallback([=] {
		raw->contactsChanges.fire({});
	});
	d->contactsObserver = [[[NSNotificationCenter defaultCenter]
		addObserverForName:CNContactStoreDidChangeNotification
		object:nil
		queue:[NSOperationQueue mainQueue]
		usingBlock:^(NSNotification *) {
			if (!raw->contactsDebounce.isActive()) {
				raw->contactsDebounce.callOnce(kContactsChangeDebounce);
			}
		}] retain];
	LOG(("BlueBubbles: reading iMessage from the local Messages database."));
	return std::unique_ptr<LocalStore>(new LocalStore(std::move(d)));
}

LocalStore::LocalStore(std::unique_ptr<Private> d) : _d(std::move(d)) {
}

LocalStore::~LocalStore() {
	_d->alive.reset();
}

bool LocalStore::Handles(const QString &path) {
	return (path == u"/chat/query"_q)
		|| (path == u"/message/query"_q)
		|| !ChatGuidFromHistoryPath(path).isEmpty();
}

void LocalStore::request(
		const QString &path,
		const QUrlQuery &query,
		const QJsonObject &payload,
		std::function<void(QJsonObject, Error)> done) {
	const auto alive = Alive(_d->alive);
	const auto chatGuid = ChatGuidFromHistoryPath(path);
	const auto historyRead = !chatGuid.isEmpty();
	const auto queued = crl::now();
	auto &queue = historyRead ? _d->historyQueue : _d->queue;
	const auto worker = historyRead ? _d->historyWorker : _d->worker;
	queue.async([=, done = std::move(done)]() mutable {
		const auto started = crl::now();
		auto body = QJsonObject();
		auto error = Error::Server;
		@autoreleasepool {
			auto &database = worker->database;
			if (!database.open()) {
				error = Error::Connection;
			} else if (path == u"/chat/query"_q) {
				error = database.chats(
					std::max(qint64(0), payload.value(u"offset"_q).toInteger()),
					std::clamp(
						payload.value(u"limit"_q).toInteger(1000),
						qint64(1),
						qint64(1000)),
					body);
			} else if (path == u"/message/query"_q) {
				error = database.inbox(payload, body);
			} else if (!chatGuid.isEmpty()) {
				error = database.history(
					chatGuid,
					query.queryItemValue(u"before"_q).toLongLong(),
					std::clamp(
						query.queryItemValue(u"limit"_q).toLongLong(),
						qint64(1),
						qint64(1000)),
					body);
				LOG(("BlueBubbles: a history read waited %1 ms and took "
					"%2 ms for %3 messages."
					).arg(started - queued
					).arg(crl::now() - started
					).arg(body.value(u"data"_q).toArray().size()));
			}
		}
		Post(alive, [=, done = std::move(done)]() mutable {
			done(body, error);
		});
	});
}

void LocalStore::contacts(
		const QStringList &addresses,
		std::function<void(QJsonObject, Error)> done) {
	const auto alive = Alive(_d->alive);
	crl::async([=, done = std::move(done)]() mutable {
		auto lookup = QueryContacts(addresses);
		Post(alive, [=, done = std::move(done)]() mutable {
			LOG(("BlueBubbles: Contacts %1, %2 contacts found for %3 addresses."
				).arg(lookup.status
				).arg(lookup.matched
				).arg(addresses.size()));
			done(lookup.body, lookup.error);
		});
	});
}

void LocalStore::sendText(
		const QString &chatGuid,
		const QString &text,
		std::function<void(QJsonObject, Error)> done) {
	const auto alive = Alive(_d->alive);
	const auto guids = SendChatGuids(chatGuid);
	auto clean = text;
	clean.remove(QChar(0));
	if (guids.isEmpty() || clean.trimmed().isEmpty()) {
		crl::on_main([=, done = std::move(done)] {
			if (alive.lock()) {
				done({}, Error::Server);
			}
		});
		return;
	}
	// Sending waits for Messages, so it runs on its own thread with its
	// own connection and never holds up the reading queue.
	crl::async([=, path = _d->path, done = std::move(done)]() mutable {
		auto body = QJsonObject();
		auto error = Error::Connection;
		auto scriptError = 0;
		auto unmatched = 0;
		@autoreleasepool {
			auto database = Database(path);
			const auto baseline = database.open()
				? database.lastMessageRowId()
				: qint64(-1);
			if (baseline >= 0) {
				error = RunSendScript(kSendScript, clean, guids, scriptError);
			}
			if (baseline >= 0 && error != Error::MessagesAccess) {
				// A failed script may still have sent the text, so look
				// briefly even then.
				const auto deadline = crl::now() + ((error == Error::None
					|| error == Error::SendUnconfirmed)
						? kSendConfirmTimeout
						: kSendFailureCheck);
				while (true) {
					if (auto sent = database.sentMessage(
							guids,
							baseline,
							clean,
							&unmatched)) {
						body = std::move(*sent);
						error = Error::None;
						break;
					} else if (crl::now() >= deadline) {
						if (error == Error::None) {
							error = Error::SendUnconfirmed;
						}
						break;
					}
					std::this_thread::sleep_for(kSendPollInterval);
				}
			}
		}
		Post(alive, [=, done = std::move(done)]() mutable {
			if (error != Error::None) {
				// How many other texts this Mac sent to the chat meanwhile
				// tells a text Messages stored differently from one it
				// never stored.
				LOG(("BlueBubbles: sending through Messages failed, "
					"error %1, AppleScript error %2, %3 other sent texts "
					"in the chat."
					).arg(int(error)
					).arg(scriptError
					).arg(unmatched));
			}
			done(body, error);
		});
	});
}

void LocalStore::attachment(
		const Attachment &attachment,
		int imageWidth,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done) {
	const auto alive = Alive(_d->alive);
	const auto guid = attachment.guid;
	const auto mimeType = attachment.mimeType;
	_d->queue.async([=, worker = _d->worker, done = std::move(done)]() mutable {
		auto &database = worker->database;
		const auto file = database.open()
			? database.attachmentFile(guid)
			: std::nullopt;
		if (!file) {
			Post(alive, [done = std::move(done)] {
				done(nullptr, Error::Server);
			});
			return;
		}
		// Copying can take a while, so keep it off the database queue.
		crl::async([=, path = file->first, done = std::move(done)]() mutable {
			auto copied = CopyAttachment(path, mimeType, imageWidth);
			if (copied) {
				// The file is a QObject created here; hand it to the main
				// thread, where the callback takes ownership.
				copied->moveToThread(QCoreApplication::instance()->thread());
			}
			const auto result = std::make_shared<std::unique_ptr<QTemporaryFile>>(
				std::move(copied));
			Post(alive, [done = std::move(done), result] {
				const auto error = *result ? Error::None : Error::Server;
				done(std::move(*result), error);
			});
		});
	});
}

void LocalStore::groupAvatar(
		const QString &chatGuid,
		std::function<void(QByteArray, Error)> done) {
	const auto alive = Alive(_d->alive);
	_d->queue.async([=, worker = _d->worker, done = std::move(done)]() mutable {
		auto bytes = QByteArray();
		auto &database = worker->database;
		if (database.open()) {
			const auto photo = database.groupPhotoGuid(chatGuid);
			const auto file = photo.isEmpty()
				? std::nullopt
				: database.attachmentFile(photo);
			if (file) {
				auto source = QFile(file->first);
				if (source.open(QIODevice::ReadOnly)
					&& source.size() > 0
					&& source.size() <= kGroupAvatarSizeLimit) {
					bytes = source.readAll();
				}
			}
		}
		Post(alive, [=, done = std::move(done)]() mutable {
			done(bytes, bytes.isEmpty() ? Error::Server : Error::None);
		});
	});
}

void LocalStore::sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		const QString &name,
		std::function<void(QJsonObject, Error)> done) {
	const auto alive = Alive(_d->alive);
	const auto guids = SendChatGuids(chatGuid);
	if (guids.isEmpty()
		|| name.isEmpty()
		|| name.contains(u'/')
		|| name.startsWith(u'.')) {
		crl::on_main([=, done = std::move(done)] {
			if (alive.lock()) {
				done({}, Error::Server);
			}
		});
		return;
	}
	crl::async([=, path = _d->path, done = std::move(done)]() mutable {
		auto body = QJsonObject();
		auto error = Error::Server;
		auto scriptError = 0;
		@autoreleasepool {
			auto database = Database(path);
			const auto baseline = database.open()
				? database.lastMessageRowId()
				: qint64(-1);
			const auto staged = (baseline >= 0)
				? StageAttachment(localPath, name)
				: QString();
			if (baseline < 0) {
				error = Error::Connection;
			} else if (!staged.isEmpty()) {
				error = RunSendScript(kSendFileScript, staged, guids, scriptError);
			}
			if (!staged.isEmpty() && error != Error::MessagesAccess) {
				const auto deadline = crl::now() + ((error == Error::None
					|| error == Error::SendUnconfirmed)
						? kAttachmentConfirmTimeout
						: kSendFailureCheck);
				while (true) {
					if (auto sent = database.sentAttachment(guids, baseline, name)) {
						body = std::move(*sent);
						error = Error::None;
						break;
					} else if (crl::now() >= deadline) {
						if (error == Error::None) {
							error = Error::SendUnconfirmed;
						}
						break;
					}
					std::this_thread::sleep_for(kSendPollInterval);
				}
			}
		}
		Post(alive, [=, done = std::move(done)]() mutable {
			if (error != Error::None) {
				LOG(("BlueBubbles: sending a file through Messages failed, "
					"error %1, AppleScript error %2."
					).arg(int(error)
					).arg(scriptError));
			} else {
				LOG(("BlueBubbles: a file sent through Messages is confirmed."));
			}
			done(body, error);
		});
	});
}

void LocalStore::macAction(
		bool reply,
		const QString &chatGuid,
		const QString &messageGuid,
		const QString &argument,
		std::function<void(Error, QString)> done) {
	const auto alive = Alive(_d->alive);
	const auto guids = SendChatGuids(chatGuid);
	const auto cli = MacCliPath();
	const auto tapback = reply ? 0 : TapbackCode(argument);
	auto text = reply ? argument.trimmed() : argument;
	text.remove(QChar(0));
	if (guids.isEmpty()
		|| cli.isEmpty()
		|| messageGuid.isEmpty()
		|| (reply ? text.isEmpty() : !tapback)) {
		crl::on_main([=, done = std::move(done)] {
			if (alive.lock()) {
				done(Error::MacHelperUnavailable, QString());
			}
		});
		return;
	}
	if (text.startsWith(u'-')) {
		// Keep the CLI from reading the text as an option.
		text.prepend(u' ');
	}
	crl::async([=, path = _d->path, done = std::move(done)]() mutable {
		auto error = Error::MacHelperUnavailable;
		auto receipt = QString();
		auto detail = QString();
		auto exitCode = 0;
		@autoreleasepool {
			auto database = Database(path);
			const auto target = database.open()
				? database.macTarget(guids, messageGuid)
				: std::nullopt;
			const auto baseline = target
				? database.lastMessageRowId()
				: qint64(-1);
			if (target && baseline >= 0) {
				auto environment = QProcessEnvironment::systemEnvironment();
				for (const auto &key : environment.keys()) {
					if (key.startsWith(u"IMESSAGE_"_q)) {
						environment.remove(key);
					}
				}
				auto process = QProcess();
				process.setProcessEnvironment(environment);
				process.setStandardInputFile(QProcess::nullDevice());
				process.start(cli, {
					u"--no-events"_q,
					u"--use-secondary-instance"_q,
					u"--json"_q,
					reply ? u"reply"_q : u"react"_q,
					target->chatGuid,
					target->messageGuid,
					text,
				});
				const auto started = process.waitForStarted(kSendStartTimeout);
				auto finished = false;
				if (started) {
					finished = process.waitForFinished(kMacActionTimeout);
					if (!finished) {
						process.kill();
						process.waitForFinished();
					}
				}
				exitCode = process.exitCode();
				const auto succeeded = finished
					&& process.exitStatus() == QProcess::NormalExit
					&& !exitCode;
				const auto output = QString::fromUtf8(
					process.readAllStandardError().right(kMacOutputLimit)
					+ '\n'
					+ process.readAllStandardOutput().right(kMacOutputLimit));
				detail = LastLine(output);
				// A failed run may still have acted, so look briefly then too.
				const auto deadline = crl::now() + (!started
					? crl::time(0)
					: succeeded
					? kMacActionConfirmTimeout
					: kSendFailureCheck);
				while (true) {
					receipt = database.macReceipt(
						*target,
						baseline,
						reply,
						text,
						tapback);
					if (!receipt.isEmpty() || crl::now() >= deadline) {
						break;
					}
					std::this_thread::sleep_for(kSendPollInterval);
				}
				error = !receipt.isEmpty()
					? Error::None
					: !started
					? Error::MacHelperUnavailable
					: (!succeeded && MentionsAccess(output))
					? Error::MessagesAccess
					: Error::MacActionUnconfirmed;
			}
		}
		Post(alive, [=, done = std::move(done)]() mutable {
			if (error != Error::None) {
				LOG(("BlueBubbles: the iMessage CLI %1 failed, error %2, "
					"exit code %3: %4"
					).arg(reply ? "reply" : "reaction"
					).arg(int(error)
					).arg(exitCode
					).arg(detail));
			}
			done(error, receipt);
		});
	});
}

rpl::producer<> LocalStore::changes() const {
	return _d->changes.events();
}

rpl::producer<> LocalStore::contactsChanges() const {
	return _d->contactsChanges.events();
}

} // namespace BlueBubbles
