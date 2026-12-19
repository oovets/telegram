/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_client.h"

#include "bluebubbles/bluebubbles_local.h"

#include <QtCore/QDir>
#include <QtCore/QMimeDatabase>
#include <QtCore/QPointer>
#include <QtNetwork/QNetworkReply>

#include <algorithm>
#include <utility>

namespace BlueBubbles {
namespace {

constexpr auto kMediaIdleTimeout = 60 * 1000;
constexpr auto kReadChunkSize = qint64(64) * 1024;
constexpr auto kAttachmentSizeLimit = qint64(1024) * 1024 * 1024;
constexpr auto kThumbnailSizeLimit = qint64(8) * 1024 * 1024;
constexpr auto kGroupAvatarSizeLimit = qint64(2) * 1024 * 1024;

[[nodiscard]] Error BinaryReplyError(const QNetworkReply &reply) {
	const auto status = reply.attribute(
		QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (status == 401 || status == 403) {
		return Error::Unauthorized;
	} else if (!status || (status == 200
		&& reply.error() != QNetworkReply::NoError)) {
		return Error::Connection;
	}
	return (status == 200) ? Error::None : Error::Server;
}

[[nodiscard]] QString MediaSuffix(const Attachment &attachment, int width) {
	if (width > 0) {
		return u"png"_q;
	}
	const auto mime = QMimeDatabase().mimeTypeForName(attachment.mimeType);
	const auto suffix = mime.preferredSuffix();
	const auto safe = !suffix.isEmpty() && suffix.size() <= 12
		&& std::ranges::all_of(suffix, [](QChar ch) {
			const auto c = ch.unicode();
			return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
		});
	return safe ? suffix : u"bin"_q;
}

} // namespace

void Client::downloadAttachment(
		const Attachment &attachment,
		QObject *context,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done,
		int imageWidth) {
	const auto thumbnail = imageWidth > 0
		&& attachment.mimeType.startsWith(u"image/"_q)
		&& attachment.mimeType != u"image/gif"_q;
	if (!context) {
		return;
	} else if (attachment.guid.isEmpty()
		|| (!thumbnail && attachment.size > kAttachmentSizeLimit)) {
		done({}, Error::Server);
		return;
	} else if (_local) {
		const auto guard = QPointer<QObject>(context);
		const auto generation = _generation;
		_local->attachment(attachment, thumbnail ? imageWidth : 0, [=, this](
				std::unique_ptr<QTemporaryFile> file,
				Error error) {
			if (guard && generation == _generation) {
				done(std::move(file), error);
			}
		});
		return;
	}
	auto query = QUrlQuery();
	if (thumbnail) {
		query.addQueryItem(u"width"_q, QString::number(std::min(imageWidth, 2048)));
	}
	const auto path = u"/attachment/"_q
		+ QString::fromLatin1(QUrl::toPercentEncoding(attachment.guid))
		+ u"/download"_q;
	const auto file = std::make_shared<std::unique_ptr<QTemporaryFile>>(
		std::make_unique<QTemporaryFile>(QDir::temp().filePath(
			u"telegram-imessage-XXXXXX."_q
				+ MediaSuffix(attachment, thumbnail ? imageWidth : 0))));
	if (!(*file)->open()) {
		done({}, Error::Server);
		return;
	}
	requestBinary(
		path,
		std::move(query),
		thumbnail ? kThumbnailSizeLimit : kAttachmentSizeLimit,
		thumbnail
			? QNetworkRequest::LowPriority
			: QNetworkRequest::NormalPriority,
		context,
		[file](const QByteArray &bytes) {
			return (*file)->write(bytes) == bytes.size();
		},
		[file, done = std::move(done)](Error error) {
			if (error == Error::None && !(*file)->flush()) {
				error = Error::Server;
			}
			(*file)->close();
			done(error == Error::None ? std::move(*file) : nullptr, error);
		});
}

void Client::groupAvatar(
		const QString &chatGuid,
		QObject *context,
		std::function<void(QByteArray, Error)> done) {
	if (_local) {
		if (!context) {
			return;
		}
		const auto guard = QPointer<QObject>(context);
		const auto generation = _generation;
		_local->groupAvatar(chatGuid, [=, this](QByteArray bytes, Error error) {
			if (guard && generation == _generation) {
				done(std::move(bytes), error);
			}
		});
		return;
	}
	const auto path = u"/chat/"_q
		+ QString::fromLatin1(QUrl::toPercentEncoding(chatGuid))
		+ u"/icon"_q;
	const auto result = std::make_shared<QByteArray>();
	requestBinary(
		path,
		{},
		kGroupAvatarSizeLimit,
		QNetworkRequest::LowPriority,
		context,
		[result](
			const QByteArray &chunk) {
			result->append(chunk);
			return true;
		},
		[result, done = std::move(done)](Error error) {
			done(error == Error::None ? std::move(*result) : QByteArray(), error);
		});
}

void Client::requestBinary(
		const QString &path,
		QUrlQuery query,
		qint64 maxBytes,
		QNetworkRequest::Priority priority,
		QObject *context,
		std::function<bool(const QByteArray &)> write,
		std::function<void(Error)> done) {
	if (!context) {
		return;
	} else if (!serverConfigured()) {
		done(Error::Connection);
		return;
	}
	auto request = authenticatedRequest(path, std::move(query));
	request.setPriority(priority);
	request.setTransferTimeout(kMediaIdleTimeout);
	const auto reply = _network.get(request);
	reply->setReadBufferSize(kReadChunkSize);
	struct Transfer {
		qint64 received = 0;
		bool failed = false;
	};
	const auto transfer = std::make_shared<Transfer>();
	const auto generation = _generation;
	const auto guard = QPointer<QObject>(context);
	const auto read = [=, this, write = std::move(write)] {
		if (transfer->failed || !reply->isOpen()) {
			return;
		} else if (!guard || generation != _generation) {
			reply->abort();
			return;
		}
		const auto success = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
		if (success
			&& reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() > maxBytes) {
			transfer->failed = true;
			reply->abort();
			return;
		}
		while (reply->bytesAvailable() > 0) {
			const auto bytes = reply->read(kReadChunkSize);
			transfer->received += bytes.size();
			if (bytes.isEmpty() || transfer->received > maxBytes
				|| (success && !write(bytes))) {
				transfer->failed = true;
				reply->abort();
				return;
			}
		}
	};
	QObject::connect(reply, &QNetworkReply::readyRead, this, read);
	QObject::connect(context, &QObject::destroyed, reply, [reply] {
		if (!reply->isFinished()) {
			reply->abort();
		}
	});
	QObject::connect(reply, &QNetworkReply::finished, this, [
			=,
			this,
			done = std::move(done)] {
		reply->deleteLater();
		if (!guard || generation != _generation) {
			return;
		}
		read();
		const auto error = BinaryReplyError(*reply);
		done(transfer->failed || (!transfer->received && error == Error::None)
			? Error::Server
			: error);
	});
}

} // namespace BlueBubbles
