/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_local.h"

// Linux has no Messages database: iMessage goes through a BlueBubbles
// server there, and Open() never returns a store.
namespace BlueBubbles {

struct LocalStore::Private {
};

std::unique_ptr<LocalStore> LocalStore::Open() {
	return nullptr;
}

QString LocalStore::DatabasePath() {
	return QString();
}

QString LocalStore::MacCliPath() {
	return QString();
}

LocalStore::LocalStore(std::unique_ptr<Private> d) : _d(std::move(d)) {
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
	done({}, Error::Connection);
}

void LocalStore::contacts(
		const QStringList &addresses,
		std::function<void(QJsonObject, Error)> done) {
	done({}, Error::Unauthorized);
}

void LocalStore::attachment(
		const Attachment &attachment,
		int imageWidth,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done) {
	done(nullptr, Error::Connection);
}

void LocalStore::groupAvatar(
		const QString &chatGuid,
		std::function<void(QByteArray, Error)> done) {
	done({}, Error::Connection);
}

void LocalStore::sendText(
		const QString &chatGuid,
		const QString &text,
		std::function<void(QJsonObject, Error)> done) {
	done({}, Error::Connection);
}

void LocalStore::sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		const QString &name,
		std::function<void(QJsonObject, Error)> done) {
	done({}, Error::Connection);
}

void LocalStore::macAction(
		bool reply,
		const QString &chatGuid,
		const QString &messageGuid,
		const QString &argument,
		std::function<void(Error, QString)> done) {
	done(Error::MacHelperUnavailable, QString());
}

rpl::producer<> LocalStore::changes() const {
	return rpl::never<>();
}

rpl::producer<> LocalStore::contactsChanges() const {
	return rpl::never<>();
}

} // namespace BlueBubbles
