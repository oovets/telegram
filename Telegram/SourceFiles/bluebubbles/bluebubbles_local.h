/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "bluebubbles/bluebubbles_client.h"

#include <QtCore/QJsonObject>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryFile>
#include <QtCore/QUrlQuery>

#include <rpl/producer.h>

#include <functional>
#include <memory>

namespace BlueBubbles {

// Reads iMessage straight from the Messages database of the Mac this app
// runs on. It answers the read-only BlueBubbles endpoints with the same
// JSON shapes the server returns, so Client parses both the same way.
// Texts and files are sent through Messages with AppleScript. Replies and
// tapbacks run the iMessage CLI installed for this user, which drives
// Messages through Accessibility. Every send is confirmed from the database.
class LocalStore final {
public:
	// Returns nullptr unless this is a Mac whose Messages database this
	// process can read (Telegram needs Full Disk Access for that).
	[[nodiscard]] static std::unique_ptr<LocalStore> Open();
	[[nodiscard]] static QString DatabasePath();
	// The iMessage CLI installed for this user, or an empty string.
	[[nodiscard]] static QString MacCliPath();

	~LocalStore();

	// Whether request() answers this JSON endpoint path.
	[[nodiscard]] static bool Handles(const QString &path);

	// Every callback below runs on the main thread, and never after this
	// store is destroyed.
	void request(
		const QString &path,
		const QUrlQuery &query,
		const QJsonObject &payload,
		std::function<void(QJsonObject, Error)> done);
	// Error::Unauthorized means Contacts access is unavailable here.
	void contacts(
		const QStringList &addresses,
		std::function<void(QJsonObject, Error)> done);
	void attachment(
		const Attachment &attachment,
		int imageWidth,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done);
	void groupAvatar(
		const QString &chatGuid,
		std::function<void(QByteArray, Error)> done);
	// Sends through Messages, then reads the sent message back from the
	// database as BlueBubbles JSON. Error::MessagesAccess means macOS does
	// not let Telegram control Messages; Error::SendUnconfirmed means the
	// text may have been sent but did not show up in the database in time.
	void sendText(
		const QString &chatGuid,
		const QString &text,
		std::function<void(QJsonObject, Error)> done);
	// Sends a copy of the file the same way. `name` is the file name the
	// copy gets, by which the sent message is found.
	void sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		const QString &name,
		std::function<void(QJsonObject, Error)> done);
	// Replies to or reacts on a message through the iMessage CLI. The
	// argument is the reply text, or a reaction key such as "heart". The
	// callback gets the GUID of the reply or tapback once the database
	// has it. Error::MessagesAccess means the CLI was not allowed to drive
	// Messages; Error::MacActionUnconfirmed means it may have acted.
	void macAction(
		bool reply,
		const QString &chatGuid,
		const QString &messageGuid,
		const QString &argument,
		std::function<void(Error, QString)> done);

	// Fires (debounced) when the Messages database changes on disk.
	[[nodiscard]] rpl::producer<> changes() const;
	// Fires (debounced) when the address book changes.
	[[nodiscard]] rpl::producer<> contactsChanges() const;

	struct Private;

private:
	explicit LocalStore(std::unique_ptr<Private> d);

	const std::unique_ptr<Private> _d;

};

} // namespace BlueBubbles
