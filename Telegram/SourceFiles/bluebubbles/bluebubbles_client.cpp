/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_client.h"

#include "bluebubbles/bluebubbles_local.h"

#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QIODevice>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMimeDatabase>
#include <QtCore/QPointer>
#include <QtCore/QProcess>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QUuid>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QNetworkReply>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace BlueBubbles {
namespace {

constexpr auto kChatPageSize = 1000;
constexpr auto kInboxPageSize = 100;
constexpr auto kContactAvatarBase64Limit = 3 * 1024 * 1024;
constexpr auto kRequestTimeout = 30'000;
constexpr auto kSendTimeout = 125'000;
constexpr auto kAttachmentSendTimeout = 5 * 60 * 1000;
constexpr auto kAttachmentSizeLimit = qint64(1024) * 1024 * 1024;
constexpr auto kMacActionTimeout = 100'000;
constexpr auto kMacRequestLimit = 64 * 1024;
constexpr auto kMacReceiptLimit = 4096;
const auto kSshProgram = u"/usr/bin/ssh"_q;

class MacActionProcess final : public QProcess {
public:
	MacActionProcess(QObject *parent, std::function<void(Error, QString)> done)
	: QProcess(parent)
	, _done(std::move(done)) {
	}

	~MacActionProcess() override {
		// Waiting for SSH can emit finished during the parent's destruction.
		blockSignals(true);
		if (state() != QProcess::NotRunning) {
			kill();
			waitForFinished();
		}
	}

	void complete(Error error, QString messageGuid = {}) {
		if (auto done = std::exchange(_done, {})) {
			deleteLater();
			done(error, std::move(messageGuid));
		}
	}

private:
	std::function<void(Error, QString)> _done;

};

[[nodiscard]] QString MacReaction(TapbackKind kind) {
	switch (kind) {
	case TapbackKind::Love: return u"heart"_q;
	case TapbackKind::Like: return u"like"_q;
	case TapbackKind::Dislike: return u"dislike"_q;
	case TapbackKind::Laugh: return u"laugh"_q;
	case TapbackKind::Emphasize: return u"emphasize"_q;
	case TapbackKind::Question: return u"question"_q;
	case TapbackKind::Custom: return {};
	}
	return {};
}

class SendBody final : public QIODevice {
public:
	explicit SendBody(
		QByteArray prefix,
		std::unique_ptr<QFile> file = {},
		QByteArray suffix = {})
	: _prefix(std::move(prefix))
	, _file(std::move(file))
	, _suffix(std::move(suffix))
	, _suffixOffset(_prefix.size() + (_file ? _file->size() : 0))
	, _size(_suffixOffset + _suffix.size()) {
		QIODevice::open(QIODevice::ReadOnly);
	}

	qint64 size() const override {
		return _size;
	}

	bool isSequential() const override {
		return true;
	}

	bool reset() override {
		return false;
	}

	qint64 bytesAvailable() const override {
		return _size - _offset + QIODevice::bytesAvailable();
	}

protected:
	qint64 readData(char *data, qint64 maxSize) override {
		if (_offset == _size) {
			return -1;
		} else if (_offset < _prefix.size()) {
			const auto count = std::min(maxSize, qint64(_prefix.size()) - _offset);
			std::memcpy(data, _prefix.constData() + _offset, size_t(count));
			_offset += count;
			return count;
		} else if (_offset < _suffixOffset) {
			const auto count = _file->read(data, std::min(maxSize, _suffixOffset - _offset));
			if (count <= 0) {
				return -1;
			}
			_offset += count;
			return count;
		}
		const auto count = std::min(maxSize, _size - _offset);
		std::memcpy(data, _suffix.constData() + _offset - _suffixOffset, size_t(count));
		_offset += count;
		return count;
	}

	qint64 writeData(const char *, qint64) override {
		return -1;
	}

private:
	QByteArray _prefix;
	std::unique_ptr<QFile> _file;
	QByteArray _suffix;
	const qint64 _suffixOffset;
	const qint64 _size;
	qint64 _offset = 0;

};

[[nodiscard]] bool IsSupportedChat(const QString &guid) {
	return guid.startsWith(u"iMessage;"_q) || guid.startsWith(u"any;"_q);
}

[[nodiscard]] QString HandleName(const QJsonObject &handle) {
	const auto name = handle.value(u"displayName"_q).toString();
	return name.isEmpty() ? handle.value(u"address"_q).toString() : name;
}

[[nodiscard]] QStringList ChatParticipants(const QJsonObject &chat) {
	auto result = QStringList();
	for (const auto &participant : chat.value(u"participants"_q).toArray()) {
		const auto address = participant.toObject().value(u"address"_q).toString();
		if (!address.isEmpty()) {
			result.push_back(address);
		}
	}
	return result;
}

[[nodiscard]] QString GroupPhotoGuid(const QJsonObject &chat) {
	auto result = QString();
	for (const auto &property : chat.value(u"properties"_q).toArray()) {
		const auto guid = property.toObject().value(u"groupPhotoGuid"_q).toString();
		if (!guid.isEmpty()) {
			result = guid;
		}
	}
	return result;
}

[[nodiscard]] Contact ParseContact(const QJsonObject &value) {
	auto result = Contact();
	const auto identifier = value.value(u"id"_q).toVariant().toString();
	if (!identifier.isEmpty()) {
		result.id = value.value(u"sourceType"_q).toString() + u":"_q + identifier;
	}
	result.name = value.value(u"displayName"_q).toString().trimmed();
	if (result.name.isEmpty()) {
		result.name = (value.value(u"firstName"_q).toString()
			+ u" "_q + value.value(u"lastName"_q).toString()).simplified();
	}
	if (result.name.isEmpty()) {
		result.name = value.value(u"nickname"_q).toString().trimmed();
	}
	for (const auto &field : { u"phoneNumbers"_q, u"emails"_q }) {
		for (const auto &entry : value.value(field).toArray()) {
			const auto address = entry.isString()
				? entry.toString()
				: entry.toObject().value(u"address"_q).toString();
			if (!address.isEmpty()) {
				result.addresses.push_back(address);
			}
		}
	}
	const auto encoded = value.value(u"avatar"_q).toString();
	if (encoded.size() <= kContactAvatarBase64Limit) {
		result.avatar = QByteArray::fromBase64(
			encoded.toLatin1(),
			QByteArray::AbortOnBase64DecodingErrors);
	}
	return result;
}

[[nodiscard]] QString ChatTitle(const QJsonObject &chat, const QString &guid) {
	const auto name = chat.value(u"displayName"_q).toString();
	if (!name.isEmpty()) {
		return name;
	}
	auto names = QStringList();
	for (const auto &participant : chat.value(u"participants"_q).toArray()) {
		const auto name = HandleName(participant.toObject());
		if (!name.isEmpty()) {
			names.push_back(name);
		}
	}
	if (!names.empty()) {
		return names.join(u", "_q);
	}
	const auto identifier = chat.value(u"chatIdentifier"_q).toString();
	return identifier.isEmpty() ? guid : identifier;
}

[[nodiscard]] Attachment ParseAttachment(const QJsonObject &value) {
	const auto rawName = value.value(u"transferName"_q).toString();
	auto name = rawName.section(u'/', -1).section(u'\\', -1).left(255);
	auto mimeType = value.value(u"mimeType"_q).toString().toLower();
	if (mimeType.isEmpty() && !name.isEmpty()) {
		mimeType = QMimeDatabase().mimeTypeForFile(
			name,
			QMimeDatabase::MatchExtension).name();
	}
	return {
		.guid = value.value(u"guid"_q).toString(),
		.fileName = std::move(name),
		.mimeType = std::move(mimeType),
		.size = std::max(qint64(0), value.value(u"totalBytes"_q).toInteger()),
		.width = std::max(0, value.value(u"width"_q).toInt()),
		.height = std::max(0, value.value(u"height"_q).toInt()),
	};
}

[[nodiscard]] QString PreviewString(QJsonValue value, const QJsonArray &objects) {
	for (auto depth = 0; value.isObject() && depth != 4; ++depth) {
		const auto object = value.toObject();
		const auto index = object.value(u"UID"_q).toInt(-1);
		value = (index >= 0)
			? objects.at(index)
			: object.value(u"NS.relative"_q);
	}
	return value.toString();
}

[[nodiscard]] QUrl PreviewUrl(const QString &url) {
	const auto parsed = QUrl(url, QUrl::StrictMode);
	return (parsed.isValid() && !parsed.host().isEmpty()
		&& !parsed.authority().contains(u'@')
		&& (parsed.scheme() == u"http"_q || parsed.scheme() == u"https"_q))
		? parsed
		: QUrl();
}

[[nodiscard]] LinkPreview ParseLinkPreview(const QJsonArray &archives) {
	for (const auto &archive : archives) {
		const auto objects = archive.toObject().value(u"$objects"_q).toArray();
		const auto metadata = objects.at(2).toObject();
		auto url = PreviewUrl(PreviewString(metadata.value(u"originalURL"_q), objects));
		if (url.isEmpty()) {
			url = PreviewUrl(PreviewString(metadata.value(u"URL"_q), objects));
		}
		if (!url.isEmpty()) {
			return {
				.url = std::move(url),
				.title = PreviewString(metadata.value(u"title"_q), objects).left(256),
				.description = PreviewString(metadata.value(u"summary"_q), objects).left(1024),
			};
		}
	}
	return {};
}

[[nodiscard]] Message ParseMessage(const QJsonObject &value) {
	const auto handle = value.value(u"handle"_q).toObject();
	auto reply = value.value(u"threadOriginatorGuid"_q).toString();
	if (reply.startsWith(u"p:"_q)) {
		reply = reply.section(u'/', 1, 1);
	} else if (reply.startsWith(u"bp:"_q)) {
		reply.remove(0, 3);
	}
	const auto replyId = QUuid::fromString(reply);
	auto result = Message{
		.guid = value.value(u"guid"_q).toString(),
		.text = value.value(u"text"_q).toString().remove(
			QChar::ObjectReplacementCharacter),
		.sender = HandleName(handle),
		.senderAddress = handle.value(u"address"_q).toString(),
		.replyToGuid = replyId.isNull()
			? QString()
			: replyId.toString(QUuid::WithoutBraces).toUpper(),
		.date = value.value(u"dateCreated"_q).toInteger(),
		.outgoing = value.value(u"isFromMe"_q).toBool(),
		.linkPreview = ParseLinkPreview(value.value(u"payloadData"_q).toArray()),
		.tapback = ParseTapback(value),
	};
	for (const auto &entry : value.value(u"attachments"_q).toArray()) {
		const auto object = entry.toObject();
		if (object.value(u"guid"_q).toString().isEmpty()) {
			continue;
		}
		auto attachment = ParseAttachment(object);
		if (!result.linkPreview.url.isEmpty()
			&& attachment.fileName.contains(u"pluginPayloadAttachment"_q)) {
			if (result.linkPreview.image.guid.isEmpty()
				|| result.linkPreview.image.size < attachment.size) {
				result.linkPreview.image = std::move(attachment);
			}
		} else if (!object.value(u"hideAttachment"_q).toBool()) {
			result.attachments.push_back(std::move(attachment));
		}
	}
	return result;
}

[[nodiscard]] InboxMessage ParseInboxMessage(const QJsonObject &value) {
	auto result = InboxMessage{
		.message = ParseMessage(value),
		.rowId = value.value(u"originalROWID"_q).toInteger(),
	};
	auto filtered = false;
	for (const auto &entry : value.value(u"chats"_q).toArray()) {
		const auto chat = entry.toObject();
		const auto guid = chat.value(u"guid"_q).toString();
		if (IsSupportedChat(guid)) {
			filtered = chat.value(u"isFiltered"_q).toBool();
			result.chatGuid = guid;
			result.chatTitle = ChatTitle(chat, guid);
			break;
		}
	}
	// Messages doesn't announce unknown senders or junk either.
	result.incomingContent = !result.chatGuid.isEmpty()
		&& !filtered
		&& !result.message.guid.isEmpty()
		&& !result.message.outgoing
		&& !result.message.tapback
		&& value.value(u"associatedMessageGuid"_q).toString().isEmpty()
		&& !value.value(u"isSystemMessage"_q).toBool()
		&& !value.value(u"isServiceMessage"_q).toBool()
		&& !value.value(u"isSpam"_q).toBool()
		&& value.value(u"dateRead"_q).toInteger() <= 0
		&& value.value(u"dateRetracted"_q).toInteger() <= 0
		&& (!result.message.text.trimmed().isEmpty()
			|| !result.message.attachments.empty()
			|| value.value(u"hasPayloadData"_q).toBool());
	return result;
}

[[nodiscard]] Error ReplyError(
		const QNetworkReply &reply,
		const QJsonObject &body,
		bool sending) {
	const auto status = reply.attribute(
		QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (status == 401 || status == 403) {
		return Error::Unauthorized;
	} else if (status == 0
		|| reply.error() == QNetworkReply::OperationCanceledError) {
		return sending ? Error::SendUnconfirmed : Error::Connection;
	} else if (status >= 500 && sending) {
		return body.value(u"data"_q).toObject().value(u"error"_q).toInt()
			? Error::Server
			: Error::SendUnconfirmed;
	} else if (status < 200 || status >= 300) {
		return Error::Server;
	} else if (reply.error() != QNetworkReply::NoError || body.isEmpty()) {
		return sending ? Error::SendUnconfirmed : Error::Server;
	}
	return Error::None;
}

} // namespace

bool IsValidMacHost(const QString &host) {
	static const auto pattern = QRegularExpression(
		u"\\A(?:[A-Za-z0-9_][A-Za-z0-9_.-]*@)?[A-Za-z0-9][A-Za-z0-9_.-]*\\z"_q);
	return host.size() <= 255 && pattern.match(host).hasMatch();
}

bool MacHelperSupported() {
#ifdef Q_OS_UNIX
	return QFileInfo(kSshProgram).isExecutable();
#else // Q_OS_UNIX
	return false;
#endif // Q_OS_UNIX
}

void RunMacAction(
		const QString &host,
		MacAction action,
		QObject *context,
		std::function<void(Error, QString)> done) {
	const auto reply = (action.type == MacActionType::Reply);
	const auto reaction = MacReaction(action.reaction);
	const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
	const auto payload = QJsonDocument(QJsonObject{
		{ u"version"_q, 1 },
		{ u"id"_q, id },
		{ u"op"_q, reply ? u"reply"_q : u"react"_q },
		{ u"chat"_q, action.chat },
		{ u"message"_q, action.message },
		{ reply ? u"text"_q : u"reaction"_q, reply ? action.text : reaction },
	}).toJson(QJsonDocument::Compact) + '\n';
	if (!IsValidMacHost(host)
		|| !MacHelperSupported()
		|| action.chat.isEmpty()
		|| action.message.isEmpty()
		|| (reply ? action.text.trimmed().isEmpty() : reaction.isEmpty())
		|| payload.size() > kMacRequestLimit) {
		QTimer::singleShot(0, context, [done = std::move(done)] {
			done(Error::MacHelperUnavailable, {});
		});
		return;
	}

	const auto process = new MacActionProcess(context, std::move(done));
	const auto receipt = std::make_shared<QByteArray>();
	QObject::connect(process, &QProcess::started, process, [=] {
		process->write(payload);
		process->closeWriteChannel();
	});
	const auto collect = [=] {
		if (receipt->size() <= kMacReceiptLimit) {
			const auto output = process->readAllStandardOutput();
			const auto available = kMacReceiptLimit + 1 - receipt->size();
			receipt->append(output.first(std::min(available, output.size())));
		}
		return receipt->size() <= kMacReceiptLimit;
	};
	QObject::connect(process, &QProcess::readyReadStandardOutput, process, [=] {
		if (!collect()) {
			process->kill();
		}
	});
	QObject::connect(process, &QProcess::errorOccurred, process, [=](QProcess::ProcessError error) {
		if (error == QProcess::FailedToStart) {
			process->complete(Error::MacHelperUnavailable);
		}
	});
	QObject::connect(process, &QProcess::finished, process, [=](int code, QProcess::ExitStatus exit) {
		if (exit != QProcess::NormalExit || !collect()) {
			process->complete(Error::MacActionUnconfirmed);
			return;
		} else if (code == 126 || code == 127) {
			process->complete(Error::MacHelperUnavailable);
			return;
		}
		const auto result = QJsonDocument::fromJson(*receipt).object();
		const auto status = result.value(u"status"_q).toString();
		if (code != 0 || result.value(u"version"_q).toInt() != 1
			|| result.value(u"id"_q).toString() != id) {
			process->complete(Error::MacActionUnconfirmed);
		} else if (status == u"confirmed"_q) {
			const auto guid = QUuid::fromString(
				result.value(u"messageGuid"_q).toString());
			process->complete(Error::None, guid.isNull()
				? QString()
				: guid.toString(QUuid::WithoutBraces).toUpper());
		} else if (status == u"rejected"_q) {
			process->complete(Error::MacHelperUnavailable);
		} else {
			process->complete(Error::MacActionUnconfirmed);
		}
	});
	QTimer::singleShot(kMacActionTimeout, process, [=] { process->kill(); });
	process->setStandardErrorFile(QProcess::nullDevice());
	process->start(kSshProgram, {
		u"-Tax"_q,
		u"-S"_q, u"none"_q,
		u"-oBatchMode=yes"_q,
		u"-oStrictHostKeyChecking=yes"_q,
		u"-oClearAllForwardings=yes"_q,
		u"-oPermitLocalCommand=no"_q,
		u"-oConnectTimeout=8"_q,
		u"--"_q,
		host,
		u"exec \"$HOME/.local/libexec/tdesktop-imessage-helper\""_q,
	});
}

struct Client::ChatQuery {
	QPointer<QObject> context;
	std::function<void(std::vector<Chat>, Error)> done;
	std::vector<Chat> chats;
	QSet<QString> seen;
	int offset = 0;
};

struct Client::InboxQuery {
	QPointer<QObject> context;
	std::function<void(std::vector<InboxMessage>, Error)> done;
	std::vector<InboxMessage> rows;
	qint64 after = 0;
	qint64 through = 0;
	qint64 offset = 0;
};

Client::Client()
: _local(LocalStore::Open()) {
	_network.setProxy(QNetworkProxy::NoProxy);
}

Client::~Client() = default;

bool Client::configure(const QString &url, const QString &password) {
	auto server = QUrl(url.trimmed(), QUrl::StrictMode);
	if (!server.isValid()
		|| server.host().isEmpty()
		|| server.authority().contains(u'@')
		|| server.hasQuery()
		|| server.hasFragment()
		|| (server.scheme() != u"http"_q && server.scheme() != u"https"_q)
		|| password.trimmed().isEmpty()) {
		return false;
	}
	server = server.adjusted(
		QUrl::NormalizePathSegments | QUrl::StripTrailingSlash);
	if (_serverUrl != server || _password != password) {
		_serverUrl = std::move(server);
		_password = password;
		++_generation;
	}
	return true;
}

void Client::clearConfiguration() {
	_serverUrl.clear();
	_password.clear();
	++_generation;
}

bool Client::configured() const {
	return serverConfigured() || readsLocally();
}

bool Client::serverConfigured() const {
	return !_serverUrl.isEmpty();
}

bool Client::readsLocally() const {
	return (_local != nullptr);
}

bool Client::macActionsLocal() const {
	return _local && !LocalStore::MacCliPath().isEmpty();
}

void Client::localMacAction(
		MacAction action,
		QObject *context,
		std::function<void(Error, QString)> done) {
	if (!_local) {
		QTimer::singleShot(0, context, [done = std::move(done)] {
			done(Error::MacHelperUnavailable, {});
		});
		return;
	}
	const auto reply = (action.type == MacActionType::Reply);
	const auto guard = QPointer<QObject>(context);
	const auto generation = _generation;
	_local->macAction(
		reply,
		action.chat,
		action.message,
		reply ? action.text : MacReaction(action.reaction),
		[=](Error error, QString receipt) {
			if (guard && generation == _generation) {
				done(error, receipt);
			}
		});
}

rpl::producer<> Client::localChanges() const {
	return _local ? _local->changes() : rpl::never<>();
}

rpl::producer<> Client::localContactsChanges() const {
	return _local ? _local->contactsChanges() : rpl::never<>();
}

QString Client::serverUrl() const {
	return _serverUrl.toString(QUrl::FullyEncoded);
}

quint64 Client::generation() const {
	return _generation;
}

void Client::chats(
		QObject *context,
		std::function<void(std::vector<Chat>, Error)> done) {
	auto query = std::make_shared<ChatQuery>();
	query->context = context;
	query->done = std::move(done);
	requestChatPage(query);
}

void Client::inbox(
		qint64 afterRowId,
		QObject *context,
		std::function<void(std::vector<InboxMessage>, Error)> done) {
	const auto query = std::make_shared<InboxQuery>();
	query->context = context;
	query->done = std::move(done);
	query->after = afterRowId;
	requestInboxPage(query);
}

void Client::requestInboxPage(const std::shared_ptr<InboxQuery> &query) {
	const auto baseline = (query->after < 0);
	const auto limit = baseline ? 1 : kInboxPageSize;
	auto where = QJsonArray{ QJsonObject{
		{ u"statement"_q, u"message.service = :service"_q },
		{ u"args"_q, QJsonObject{ { u"service"_q, u"iMessage"_q } } },
	} };
	if (!baseline) {
		where.push_back(QJsonObject{
			{ u"statement"_q, u"message.ROWID > :startRowId"_q },
			{ u"args"_q, QJsonObject{ { u"startRowId"_q, query->after } } },
		});
	}
	if (query->through) {
		where.push_back(QJsonObject{
			{ u"statement"_q, u"message.ROWID <= :endRowId"_q },
			{ u"args"_q, QJsonObject{ { u"endRowId"_q, query->through } } },
		});
	}
	const auto payload = QJsonObject{
		{ u"where"_q, where },
		{ u"with"_q, baseline
			? QJsonArray()
			: QJsonArray{ u"chats"_q, u"attachments"_q } },
		{ u"sort"_q, u"DESC"_q },
		{ u"offset"_q, query->offset },
		{ u"limit"_q, limit },
	};
	request(u"/message/query"_q, {}, payload, false, query->context, [=, this](
			QJsonObject body,
			Error error) {
		const auto data = body.value(u"data"_q);
		if (error != Error::None || !data.isArray()) {
			query->done({}, (error == Error::None) ? Error::Server : error);
			return;
		}
		const auto page = data.toArray();
		const auto total = body.value(u"metadata"_q).toObject().value(u"total"_q);
		const auto more = !baseline && page.size() == limit
			&& (total.isUndefined() || query->offset + limit < total.toInteger());
		if (more && !query->through) {
			// Freeze the row range before paging the date-sorted results.
			for (const auto &entry : page) {
				query->through = std::max(query->through,
					entry.toObject().value(u"originalROWID"_q).toInteger());
			}
			if (query->through <= query->after) {
				query->done({}, Error::Server);
				return;
			}
			requestInboxPage(query);
			return;
		}
		for (const auto &entry : page) {
			auto result = ParseInboxMessage(entry.toObject());
			if (result.rowId > 0) {
				query->rows.push_back(std::move(result));
			}
		}
		if (more) {
			query->offset += limit;
			requestInboxPage(query);
		} else {
			query->done(std::move(query->rows), Error::None);
		}
	}, QNetworkRequest::LowPriority);
}

namespace {

void DeliverContacts(
		const std::function<void(std::vector<Contact>, Error)> &done,
		const QJsonObject &body,
		Error error) {
	const auto data = body.value(u"data"_q);
	if (error != Error::None || !data.isArray()) {
		done({}, (error == Error::None) ? Error::Server : error);
		return;
	}
	auto result = std::vector<Contact>();
	const auto entries = data.toArray();
	result.reserve(entries.size());
	for (const auto &entry : entries) {
		auto item = ParseContact(entry.toObject());
		if (!item.addresses.empty()) {
			result.push_back(std::move(item));
		}
	}
	done(std::move(result), Error::None);
}

} // namespace

void Client::contacts(
		const QStringList &addresses,
		QObject *context,
		std::function<void(std::vector<Contact>, Error)> done) {
	if (addresses.empty()) {
		if (context) {
			done({}, Error::None);
		}
		return;
	} else if (!_local) {
		serverContacts(addresses, context, std::move(done));
		return;
	}
	const auto guard = QPointer<QObject>(context);
	const auto generation = _generation;
	_local->contacts(addresses, [=, this](QJsonObject body, Error error) {
		if (!guard || generation != _generation) {
			return;
		} else if (error == Error::Unauthorized) {
			// No Contacts access here: ask the server, or show addresses
			// and try again later.
			if (serverConfigured()) {
				serverContacts(addresses, guard.data(), done);
			} else {
				done({}, Error::Unauthorized);
			}
			return;
		}
		DeliverContacts(done, body, error);
	});
}

void Client::serverContacts(
		const QStringList &addresses,
		QObject *context,
		std::function<void(std::vector<Contact>, Error)> done) {
	if (addresses.empty() || !serverConfigured()) {
		if (context) {
			done({}, addresses.empty() ? Error::None : Error::Connection);
		}
		return;
	}
	const auto payload = QJsonObject{
		{ u"addresses"_q, QJsonArray::fromStringList(addresses) },
		{ u"extraProperties"_q, QJsonArray{ u"contactThumbnailImage"_q } },
	};
	request(u"/contact/query"_q, {}, payload, false, context, [=](
			QJsonObject body,
			Error error) {
		DeliverContacts(done, body, error);
	});
}

void Client::requestChatPage(const std::shared_ptr<ChatQuery> &query) {
	const auto payload = QJsonObject{
		{ u"with"_q, QJsonArray{ u"lastmessage"_q } },
		{ u"offset"_q, query->offset },
		{ u"limit"_q, kChatPageSize },
	};
	request(u"/chat/query"_q, {}, payload, false, query->context, [this, query](
			QJsonObject body,
			Error error) {
		const auto data = body.value(u"data"_q);
		if (error != Error::None || !data.isArray()) {
			query->done({}, (error == Error::None) ? Error::Server : error);
			return;
		}
		const auto page = data.toArray();
		for (const auto &value : page) {
			const auto chat = value.toObject();
			const auto guid = chat.value(u"guid"_q).toString();
			if (IsSupportedChat(guid) && !query->seen.contains(guid)) {
				query->seen.insert(guid);
				const auto last = chat.value(u"lastMessage"_q).toObject();
				const auto kind = guid.mid(guid.indexOf(u';'));
				const auto group = kind.startsWith(u";+;"_q)
					|| chat.value(u"style"_q).toInt() == 43;
				const auto named = !chat.value(u"displayName"_q).toString().trimmed().isEmpty();
				auto preview = ParseMessage(last);
				query->chats.push_back({
					.guid = guid,
					.title = ChatTitle(chat, guid),
					.lastMessageDate = last.value(u"dateCreated"_q).toInteger(
						last.value(u"dateDelivered"_q).toInteger()),
					.lastMessageText = std::move(preview.text),
					.lastMessageOutgoing = preview.outgoing,
					.unreadCount = std::max(
						chat.value(u"unreadCount"_q).toInt(),
						0),
					.isGroup = group,
					.hasExplicitTitle = named,
					.participants = ChatParticipants(chat),
					.directAddress = (!group && kind.startsWith(u";-;"_q))
						? kind.mid(3)
						: QString(),
					.groupPhotoGuid = group ? GroupPhotoGuid(chat) : QString(),
				});
			}
		}
		query->offset += page.size();
		const auto total = body.value(u"metadata"_q).toObject().value(u"total"_q);
		if (page.size() == kChatPageSize && query->offset < total.toInt()) {
			requestChatPage(query);
			return;
		}
		std::ranges::sort(query->chats, [](const Chat &a, const Chat &b) {
			return (a.lastMessageDate != b.lastMessageDate)
				? (a.lastMessageDate > b.lastMessageDate)
				: (a.guid < b.guid);
		});
		query->done(std::move(query->chats), Error::None);
	});
}

void Client::history(
		const QString &chatGuid,
		qint64 before,
		QObject *context,
		std::function<void(std::vector<Message>, Error)> done) {
	const auto path = u"/chat/"_q
		+ QString::fromLatin1(QUrl::toPercentEncoding(chatGuid))
		+ u"/message"_q;
	auto query = QUrlQuery();
	const auto limit = kHistoryPageSize + (before > 0 ? 1 : 0);
	query.addQueryItem(u"limit"_q, QString::number(limit));
	query.addQueryItem(u"sort"_q, u"DESC"_q);
	query.addQueryItem(
		u"with"_q,
		u"attachments,message.payload-data,message.attributed-body"_q);
	if (before > 0) {
		// BlueBubbles rounds database timestamps down to milliseconds.
		const auto upper = before + (before < std::numeric_limits<qint64>::max());
		query.addQueryItem(u"before"_q, QString::number(upper));
	}
	request(path, std::move(query), {}, false, context, [
			done = std::move(done)](
			QJsonObject body,
			Error error) {
		const auto data = body.value(u"data"_q);
		if (error != Error::None || !data.isArray()) {
			done({}, (error == Error::None) ? Error::Server : error);
			return;
		}
		auto result = std::vector<Message>();
		const auto page = data.toArray();
		result.reserve(page.size());
		for (const auto &value : page) {
			auto message = ParseMessage(value.toObject());
			if (!message.guid.isEmpty()) {
				result.push_back(std::move(message));
			}
		}
		std::ranges::stable_sort(result, std::greater<>(), &Message::date);
		done(std::move(result), Error::None);
	}, QNetworkRequest::HighPriority);
}

void Client::send(
		const QString &chatGuid,
		const QString &text,
		QObject *context,
		std::function<void(Message, Error)> done) {
	if (!IsSupportedChat(chatGuid) || text.trimmed().isEmpty()) {
		done({}, Error::Server);
		return;
	}
	if (_local) {
		const auto guard = QPointer<QObject>(context);
		const auto generation = _generation;
		_local->sendText(chatGuid, text, [=](QJsonObject data, Error error) {
			if (!guard || generation != _generation) {
				return;
			} else if (error != Error::None) {
				done({}, error);
				return;
			}
			auto message = ParseMessage(data);
			if (message.guid.isEmpty() || !message.outgoing) {
				done({}, Error::SendUnconfirmed);
				return;
			}
			done(std::move(message), Error::None);
		});
		return;
	}
	const auto tempGuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
	const auto payload = QJsonObject{
		{ u"chatGuid"_q, chatGuid },
		{ u"message"_q, text },
		{ u"tempGuid"_q, tempGuid },
		{ u"method"_q, u"apple-script"_q },
	};
	request(u"/message/text"_q, {}, payload, true, context, [
			done = std::move(done),
			tempGuid](QJsonObject body, Error error) {
		if (error != Error::None) {
			done({}, error);
			return;
		}
		const auto data = body.value(u"data"_q).toObject();
		auto message = ParseMessage(data);
		if (message.guid.isEmpty()
			|| !message.outgoing
			|| data.value(u"tempGuid"_q).toString() != tempGuid) {
			done({}, Error::SendUnconfirmed);
			return;
		}
		done(std::move(message), Error::None);
	});
}

void Client::sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		QObject *context,
		std::function<void(Message, Error)> done) {
	if (!context) {
		return;
	} else if (!_local && !serverConfigured()) {
		done({}, Error::Connection);
		return;
	}
	const auto info = QFileInfo(localPath);
	const auto suffix = info.suffix().toLower().toLatin1();
	const auto validSuffix = !suffix.isEmpty() && suffix.size() <= 12
		&& std::ranges::all_of(suffix, [](char ch) {
			return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
		});
	if (!IsSupportedChat(chatGuid) || !info.isFile() || !validSuffix) {
		done({}, Error::Server);
		return;
	}
	auto file = std::make_unique<QFile>(localPath);
	if (!file->open(QIODevice::ReadOnly)
		|| file->size() <= 0 || file->size() > kAttachmentSizeLimit) {
		done({}, Error::Server);
		return;
	}
	const auto uuid = QUuid::createUuid();
	const auto tempGuid = uuid.toString(QUuid::WithoutBraces);
	const auto boundary = "TelegramBlueBubbles" + uuid.toByteArray(QUuid::Id128);
	const auto fileName = "imessage-" + uuid.toByteArray(QUuid::Id128) + '.' + suffix;
	if (_local) {
		file.reset();
		const auto guard = QPointer<QObject>(context);
		const auto generation = _generation;
		_local->sendAttachment(
			chatGuid,
			localPath,
			QString::fromLatin1(fileName),
			[=](QJsonObject data, Error error) {
				if (!guard || generation != _generation) {
					return;
				} else if (error != Error::None) {
					done({}, error);
					return;
				}
				auto message = ParseMessage(data);
				if (message.guid.isEmpty() || !message.outgoing) {
					done({}, Error::SendUnconfirmed);
					return;
				}
				done(std::move(message), Error::None);
			});
		return;
	}
	const auto mimeType = QMimeDatabase().mimeTypeForFile(
		info,
		QMimeDatabase::MatchExtension).name().toLatin1();
	auto prefix = QByteArray();
	const auto appendField = [&](const QByteArray &name, const QByteArray &value) {
		prefix += "--" + boundary + "\r\n"
			+ "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n"
			+ value + "\r\n";
	};
	appendField("chatGuid", chatGuid.toUtf8());
	appendField("tempGuid", tempGuid.toLatin1());
	appendField("method", "apple-script");
	appendField("name", fileName);
	prefix += "--" + boundary + "\r\n"
		+ "Content-Disposition: form-data; name=\"attachment\"; filename=\""
		+ fileName + "\"\r\nContent-Type: " + mimeType + "\r\n\r\n";
	const auto suffixBody = "\r\n--" + boundary + "--\r\n";
	auto request = authenticatedRequest(u"/message/attachment"_q, {});
	request.setRawHeader("Accept", "application/json");
	request.setRawHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
	request.setTransferTimeout(kAttachmentSendTimeout);
	const auto upload = new SendBody(std::move(prefix), std::move(file), suffixBody);
	const auto reply = postWithoutReplay(std::move(request), upload, upload->size());
	finishJsonRequest(reply, true, context, [done = std::move(done), tempGuid](
			QJsonObject body,
			Error error) {
		if (error != Error::None) {
			done({}, error);
			return;
		}
		const auto data = body.value(u"data"_q).toObject();
		const auto reportedTempGuid = data.value(u"tempGuid"_q).toString();
		auto message = ParseMessage(data);
		if (data.value(u"error"_q).toInt() != 0) {
			done({}, Error::Server);
		} else if (message.guid.isEmpty() || !message.outgoing
			|| (!reportedTempGuid.isEmpty() && reportedTempGuid != tempGuid)) {
			done({}, Error::SendUnconfirmed);
		} else {
			done(std::move(message), Error::None);
		}
	});
}

QNetworkRequest Client::authenticatedRequest(
		const QString &path,
		QUrlQuery query) const {
	auto url = _serverUrl;
	url.setPath(
		url.path(QUrl::FullyEncoded) + u"/api/v1"_q + path,
		QUrl::StrictMode);
	query.addQueryItem(
		u"guid"_q,
		QString::fromLatin1(QUrl::toPercentEncoding(_password)));
	url.setQuery(query);
	auto request = QNetworkRequest(url);
	request.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::ManualRedirectPolicy);
	return request;
}

QNetworkReply *Client::postWithoutReplay(
		QNetworkRequest request,
		QIODevice *upload,
		qint64 size) {
	// A send body must not be replayed after its delivery becomes uncertain.
	request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
	request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
	request.setHeader(QNetworkRequest::ContentLengthHeader, size);
	const auto reply = _network.post(request, upload);
	upload->setParent(reply);
	return reply;
}

void Client::request(
		const QString &path,
		QUrlQuery query,
		const QJsonObject &payload,
		bool sending,
		QObject *context,
		std::function<void(QJsonObject, Error)> done,
		QNetworkRequest::Priority priority) {
	if (!context) {
		return;
	} else if (_local && LocalStore::Handles(path)) {
		const auto guard = QPointer<QObject>(context);
		const auto generation = _generation;
		_local->request(path, query, payload, [=, this](
				QJsonObject body,
				Error error) {
			if (guard && generation == _generation) {
				done(std::move(body), error);
			}
		});
		return;
	} else if (!serverConfigured()) {
		done({}, Error::Connection);
		return;
	}
	auto request = authenticatedRequest(path, std::move(query));
	request.setRawHeader("Accept", "application/json");
	request.setPriority(priority);
	auto reply = static_cast<QNetworkReply*>(nullptr);
	if (payload.isEmpty()) {
		reply = _network.get(request);
	} else {
		request.setHeader(
			QNetworkRequest::ContentTypeHeader,
			u"application/json"_q);
		auto bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact);
		if (sending) {
			const auto upload = new SendBody(std::move(bytes));
			reply = postWithoutReplay(std::move(request), upload, upload->size());
		} else {
			reply = _network.post(request, bytes);
		}
	}
	finishJsonRequest(reply, sending, context, std::move(done));
	QTimer::singleShot(sending ? kSendTimeout : kRequestTimeout, reply, [reply] {
		if (!reply->isFinished()) {
			reply->abort();
		}
	});
}

void Client::finishJsonRequest(
		QNetworkReply *reply,
		bool sending,
		QObject *context,
		std::function<void(QJsonObject, Error)> done) {
	const auto generation = _generation;
	if (!sending) {
		QObject::connect(context, &QObject::destroyed, reply, [reply] {
			if (!reply->isFinished()) {
				reply->abort();
			}
		});
	}
	QObject::connect(reply, &QNetworkReply::finished, this, [
			this,
			reply,
			guard = QPointer<QObject>(context),
			generation,
			sending,
			done = std::move(done)] {
		reply->deleteLater();
		if (!guard || generation != _generation) {
			return;
		}
		const auto body = reply->isOpen()
			? QJsonDocument::fromJson(reply->readAll()).object()
			: QJsonObject();
		done(body, ReplyError(*reply, body, sending));
	});
}

#ifndef Q_OS_MAC

struct LocalStore::Private {
};

std::unique_ptr<LocalStore> LocalStore::Open() {
	return nullptr;
}

QString LocalStore::DatabasePath() {
	return {};
}

QString LocalStore::MacCliPath() {
	return {};
}

LocalStore::~LocalStore() = default;

bool LocalStore::Handles(const QString &path) {
	return false;
}

void LocalStore::request(
		const QString &path,
		const QUrlQuery &query,
		const QJsonObject &payload,
		std::function<void(QJsonObject, Error)> done) {
}

void LocalStore::contacts(
		const QStringList &addresses,
		std::function<void(QJsonObject, Error)> done) {
}

void LocalStore::attachment(
		const Attachment &attachment,
		int imageWidth,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done) {
}

void LocalStore::groupAvatar(
		const QString &chatGuid,
		std::function<void(QByteArray, Error)> done) {
}

void LocalStore::sendText(
		const QString &chatGuid,
		const QString &text,
		std::function<void(QJsonObject, Error)> done) {
}

void LocalStore::sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		const QString &name,
		std::function<void(QJsonObject, Error)> done) {
}

void LocalStore::macAction(
		bool reply,
		const QString &chatGuid,
		const QString &messageGuid,
		const QString &argument,
		std::function<void(Error, QString)> done) {
}

rpl::producer<> LocalStore::changes() const {
	return rpl::never<>();
}

rpl::producer<> LocalStore::contactsChanges() const {
	return rpl::never<>();
}

#endif // !Q_OS_MAC

} // namespace BlueBubbles
