/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "bluebubbles/bluebubbles_reactions.h"

#include <QtCore/QObject>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryFile>
#include <QtCore/QUrlQuery>
#include <QtGui/QImage>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkRequest>

#include <rpl/producer.h>

#include <functional>
#include <memory>
#include <vector>

class QJsonObject;

namespace BlueBubbles {

class LocalStore;

inline constexpr int kHistoryPageSize = 50;

struct Chat {
	QString guid;
	QString title;
	qint64 lastMessageDate = 0;
	QString lastMessageText;
	bool lastMessageOutgoing = false;
	bool isGroup = false;
	bool hasExplicitTitle = false;
	QStringList participants;
	QString directAddress;
	QString groupPhotoGuid;
	QImage avatar;

	friend bool operator==(const Chat &, const Chat &) = default;
};

struct Contact {
	QString id;
	QString name;
	QStringList addresses;
	QByteArray avatar;
};

struct Attachment {
	QString guid;
	QString fileName;
	QString mimeType;
	qint64 size = 0;
	int width = 0;
	int height = 0;

	friend bool operator==(const Attachment &, const Attachment &) = default;
};

struct LinkPreview {
	QUrl url;
	QString title;
	QString description;
	Attachment image;

	friend bool operator==(const LinkPreview &, const LinkPreview &) = default;
};

struct Message {
	QString guid;
	QString text;
	QString sender;
	QString senderAddress;
	QString replyToGuid;
	qint64 date = 0;
	bool outgoing = false;
	std::vector<Attachment> attachments;
	LinkPreview linkPreview;
	std::optional<TapbackEvent> tapback;
	std::vector<TapbackCount> reactions;

	friend bool operator==(const Message &, const Message &) = default;
};

struct InboxMessage {
	QString chatGuid;
	QString chatTitle;
	Message message;
	qint64 rowId = 0;
	bool incomingContent = false;
};

enum class Error {
	None,
	Unauthorized,
	Connection,
	Server,
	SendUnconfirmed,
	MacHelperUnavailable,
	MacActionUnconfirmed,
	MessagesAccess,
};

enum class MacActionType {
	Reply,
	React,
};

struct MacAction {
	MacActionType type = MacActionType::Reply;
	QString chat;
	QString message;
	QString text;
	TapbackKind reaction = TapbackKind::Love;
};

[[nodiscard]] bool IsValidMacHost(const QString &host);
[[nodiscard]] bool MacHelperSupported();
// Runs the iMessage helper on the host over SSH.
void RunMacAction(
	const QString &host,
	MacAction action,
	QObject *context,
	std::function<void(Error, QString)> done);

class Client final : public QObject {
public:
	Client();
	~Client() override;

	[[nodiscard]] bool configure(const QString &url, const QString &password);
	void clearConfiguration();
	// True when chats can be read, from the server or the local Mac.
	[[nodiscard]] bool configured() const;
	// True when a BlueBubbles server is set up.
	[[nodiscard]] bool serverConfigured() const;
	// True when chats, history and media come from this Mac's own
	// Messages database instead of the BlueBubbles server, and texts are
	// sent through this Mac's Messages.
	[[nodiscard]] bool readsLocally() const;
	// True when replies and tapbacks can run the iMessage CLI installed on
	// this Mac directly, without the helper or SSH.
	[[nodiscard]] bool macActionsLocal() const;
	void localMacAction(
		MacAction action,
		QObject *context,
		std::function<void(Error, QString)> done);
	// Fires when the local Messages database changes on disk.
	[[nodiscard]] rpl::producer<> localChanges() const;
	// Fires when this Mac's address book changes.
	[[nodiscard]] rpl::producer<> localContactsChanges() const;
	[[nodiscard]] QString serverUrl() const;
	[[nodiscard]] quint64 generation() const;

	void chats(
		QObject *context,
		std::function<void(std::vector<Chat>, Error)> done);
	void inbox(
		qint64 afterRowId,
		QObject *context,
		std::function<void(std::vector<InboxMessage>, Error)> done);
	void contacts(
		const QStringList &addresses,
		QObject *context,
		std::function<void(std::vector<Contact>, Error)> done);
	// Asks the BlueBubbles server only, even when this Mac's address book
	// is readable: for addresses the address book did not name.
	void serverContacts(
		const QStringList &addresses,
		QObject *context,
		std::function<void(std::vector<Contact>, Error)> done);
	void history(
		const QString &chatGuid,
		qint64 before,
		QObject *context,
		std::function<void(std::vector<Message>, Error)> done);
	void send(
		const QString &chatGuid,
		const QString &text,
		QObject *context,
		std::function<void(Message, Error)> done);
	void downloadAttachment(
		const Attachment &attachment,
		QObject *context,
		std::function<void(std::unique_ptr<QTemporaryFile>, Error)> done,
		int imageWidth = 0);
	void sendAttachment(
		const QString &chatGuid,
		const QString &localPath,
		QObject *context,
		std::function<void(Message, Error)> done);
	void groupAvatar(
		const QString &chatGuid,
		QObject *context,
		std::function<void(QByteArray, Error)> done);

private:
	struct ChatQuery;
	struct InboxQuery;

	void requestChatPage(const std::shared_ptr<ChatQuery> &query);
	void requestInboxPage(const std::shared_ptr<InboxQuery> &query);
	void request(
		const QString &path,
		QUrlQuery query,
		const QJsonObject &payload,
		bool sending,
		QObject *context,
		std::function<void(QJsonObject, Error)> done,
		QNetworkRequest::Priority priority = QNetworkRequest::NormalPriority);
	[[nodiscard]] QNetworkRequest authenticatedRequest(
		const QString &path,
		QUrlQuery query) const;
	[[nodiscard]] QNetworkReply *postWithoutReplay(
		QNetworkRequest request,
		QIODevice *upload,
		qint64 size);
	void finishJsonRequest(
		QNetworkReply *reply,
		bool sending,
		QObject *context,
		std::function<void(QJsonObject, Error)> done);
	void requestBinary(
		const QString &path,
		QUrlQuery query,
		qint64 maxBytes,
		QNetworkRequest::Priority priority,
		QObject *context,
		std::function<bool(const QByteArray &)> write,
		std::function<void(Error)> done);

	QUrl _serverUrl;
	QString _password;
	quint64 _generation = 0;
	QNetworkAccessManager _network;
	std::unique_ptr<LocalStore> _local;

};

} // namespace BlueBubbles
