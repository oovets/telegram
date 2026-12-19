/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "bluebubbles/bluebubbles_client.h"
#include "base/timer.h"

#include <QtCore/QHash>
#include <QtCore/QSet>

#include <crl/crl_time.h>
#include <rpl/rpl.h>

#include <deque>
#include <memory>
#include <optional>
#include <utility>

namespace BlueBubbles {

struct ChatList {
	std::vector<Chat> chats;
	Error error = Error::None;
	bool loading = false;
};

struct ReplyTarget {
	QString guid;
	QString name;
	QString text;

	friend bool operator==(const ReplyTarget &, const ReplyTarget &) = default;
};

struct Draft {
	QString text;
	std::optional<ReplyTarget> reply;
	Error error = Error::None;
	quint64 sendAttempt = 0;
	bool sending = false;
};

struct SendUpdate {
	QString chat;
	Message message;
};

struct IncomingMessage {
	QString chatGuid;
	QString chatTitle;
	Message message;
};

struct PendingActionView {
	QString requestId;
	std::optional<Message> reply;
	QString targetGuid;
	std::optional<TapbackKind> reaction;
	Error error = Error::None;
};

// The newest messages of a chat as last shown, so opening it again can
// show them at once while the history is read again.
struct CachedHistory {
	std::vector<Message> messages;
	qint64 latestLoadedDate = 0;
	bool hasEarlier = false;
};

struct ContactCard {
	QString name;
	QImage avatar;
};

class Workspace final : public QObject {
public:
	explicit Workspace(Client &client);
	~Workspace() override;

	[[nodiscard]] Client &client() const;
	void setConnectionSaver(
		std::function<bool(const QString &, const QString &, const QString &)> save);
	[[nodiscard]] bool configure(
		const QString &url,
		const QString &password,
		bool remember = true,
		const QString &macHost = {});
	void forgetConnection();
	[[nodiscard]] rpl::producer<> connectionChanges() const;
	[[nodiscard]] QString macHost() const;
	[[nodiscard]] bool canUseMacActions() const;
	[[nodiscard]] bool macActionBusy() const;
	[[nodiscard]] QString unconfirmedMacChat() const;

	[[nodiscard]] const ChatList &chatList() const;
	[[nodiscard]] rpl::producer<> chatListChanges() const;
	void refreshChats(bool manual = false);
	// The chat's unread incoming messages as far as this app knows: none
	// once the chat was read here or answered after them.
	[[nodiscard]] int unreadCount(const Chat &chat) const;
	// How many chats have unread messages.
	[[nodiscard]] rpl::producer<int> unreadChatsValue() const;
	// Unread messages in all chats, for the app's unread badge.
	[[nodiscard]] rpl::producer<int> unreadMessagesValue() const;
	void markChatSeen(const QString &guid);
	[[nodiscard]] const CachedHistory *cachedHistory(
		const QString &guid) const;
	void storeHistory(const QString &guid, CachedHistory history);
	// Reads the newest chats' history in the background, so they open
	// at once the first time too.
	void prefetchHistories();
	[[nodiscard]] rpl::producer<IncomingMessage> incomingMessages() const;
	[[nodiscard]] ContactCard contact(const QString &address) const;
	[[nodiscard]] rpl::producer<> contactsChanges() const;
	void resolveContacts(const std::vector<Message> &messages);

	[[nodiscard]] Draft draft(const QString &guid) const;
	[[nodiscard]] rpl::producer<QString> draftChanges() const;
	[[nodiscard]] rpl::producer<SendUpdate> sent() const;
	[[nodiscard]] rpl::producer<QString> macActionFinished() const;
	[[nodiscard]] rpl::producer<QString> pendingActionsChanges() const;
	[[nodiscard]] Error macActionError(const QString &chat) const;
	[[nodiscard]] std::vector<PendingActionView> pendingActions(
		const QString &chat) const;
	bool reconcilePendingActions(const QString &chat, std::vector<Message> &history);
	[[nodiscard]] bool canSendAttachment(const QString &chat) const;
	void setDraftText(const QString &guid, const QString &text);
	void setReplyTarget(const QString &guid, std::optional<ReplyTarget> reply);
	void send(const QString &guid, const QString &text);
	void sendAttachment(const QString &guid, const QString &localPath);
	void react(const QString &guid, const QString &message, TapbackKind kind);
	void resetMacAction(const QString &guid);
	void confirmHistoryRefresh(const QString &guid, quint64 attempt);

private:
	struct CachedContact {
		ContactCard card;
		crl::time expires = 0;
	};
	struct Connection {
		QString url;
		QString password;
		QString macHost;

		friend bool operator==(const Connection &, const Connection &) = default;
	};
	struct PendingMacAction {
		QString chat;
		bool stale = false;
	};
	struct HistoryWatermark {
		qint64 date = 0;
		QSet<QString> guids;
	};
	enum class PendingActionState { Queued, Sending, Confirmed, Unconfirmed, Failed };
	struct PendingAction {
		QString chat;
		PendingActionView view;
		std::optional<ReplyTarget> reply;
		HistoryWatermark before;
		QString receipt;
		QString observed;
		PendingActionState state = PendingActionState::Queued;

		[[nodiscard]] bool isMacAction() const {
			return !view.targetGuid.isEmpty();
		}
	};

	void resetChatList();
	void resetIncoming(bool serverChanged);
	void pollIncomingMessages();
	void queueContacts(const QStringList &addresses);
	void fetchContacts();
	void fetchServerContacts();
	void refreshChatContacts();
	void fetchGroupAvatar();
	[[nodiscard]] std::vector<Chat> resolvedChats() const;
	void publishResolvedChats();
	void sendText(const QString &chat, const QString &text);
	void dispatchText(const QString &chat);
	void markPendingUnconfirmed(PendingAction &pending);
	void runMacAction(MacAction action);
	void dispatchMacAction();
	void startPendingAction(PendingAction &pending);
	bool restorePendingMessage(const PendingAction &pending);
	void resetTextConnection(bool keepDrafts);
	void resetMacConnection(bool keepDrafts);

	Client &_client;
	std::function<bool(
		const QString &,
		const QString &,
		const QString &)> _saveConnection;
	std::optional<Connection> _pendingConnectionSave;
	QString _macHost;
	std::shared_ptr<PendingMacAction> _pendingMacAction;
	QString _unconfirmedMacChat;
	std::vector<PendingAction> _pendingActions;
	QHash<QString, Error> _macActionErrors;
	QHash<QString, HistoryWatermark> _historyWatermarks;
	QSet<QString> _ownMacTapbacks;
	QSet<QString> _observedOutgoingMessages;
	ChatList _chatList;
	std::vector<Chat> _rawChats;
	QHash<QString, CachedContact> _contacts;
	QHash<QString, QString> _pendingContacts;
	QHash<QString, QString> _pendingServerContacts;
	QSet<QString> _serverContactsTried;
	QHash<QString, QImage> _groupAvatars;
	QHash<QString, QString> _pendingGroupAvatars;
	QHash<QString, Draft> _drafts;
	crl::time _nextChatsRefresh = 0;
	base::Timer _incomingPoll;
	base::Timer _localChatsRefresh;
	std::unique_ptr<QObject> _incomingRequest;
	qint64 _incomingRowId = -1;
	qint64 _incomingBaselineDate = 0;
	QSet<QString> _incomingGuids;
	std::deque<QString> _incomingGuidOrder;
	rpl::event_stream<> _connectionChanges;
	rpl::event_stream<> _chatListChanges;
	rpl::event_stream<> _contactsChanges;
	rpl::event_stream<IncomingMessage> _incomingMessages;
	rpl::event_stream<QString> _draftChanges;
	rpl::event_stream<SendUpdate> _sent;
	rpl::event_stream<QString> _macActionFinished;
	rpl::event_stream<QString> _pendingActionsChanges;
	bool _contactsLoading = false;
	bool _serverContactsLoading = false;
	bool _groupAvatarLoading = false;
	QHash<QString, qint64> _seenDates;
	QHash<QString, CachedHistory> _historyCache;
	std::unique_ptr<QObject> _prefetchContext;
	QString _prefetching;
	std::deque<QString> _historyCacheOrder;
	rpl::variable<int> _unreadChats = 0;
	rpl::variable<int> _unreadMessages = 0;
	rpl::lifetime _lifetime;

};

[[nodiscard]] Workspace &GetWorkspace(Client &client);

} // namespace BlueBubbles
