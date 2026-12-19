/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_workspace.h"

#include <QtCore/QBuffer>
#include <QtCore/QDateTime>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QUuid>
#include <QtGui/QImageReader>

#include <algorithm>
#include <utility>

namespace BlueBubbles {
namespace {

constexpr auto kChatListRefreshInterval = 45 * crl::time(1000);
constexpr auto kLocalChatsRefreshDelay = crl::time(1000);
constexpr auto kIncomingPollInterval = 4 * crl::time(1000);
constexpr auto kIncomingGuidLimit = size_t(512);
constexpr auto kContactLifetime = 15 * 60 * crl::time(1000);
constexpr auto kContactRetryInterval = 5 * 60 * crl::time(1000);
constexpr auto kContactBatchSize = 32;
// Chats whose newest messages stay in memory, and how many of each.
constexpr auto kHistoryCacheChats = 20;
constexpr auto kPrefetchChats = 8;
constexpr auto kHistoryCacheMessages = 80;
// Phone numbers that share this many final digits are one number written
// two ways, such as +46 070... and +46 70...
constexpr auto kSubscriberDigits = 9;
constexpr auto kAvatarSize = 256;
constexpr auto kAvatarBytesLimit = 2 * 1024 * 1024;
constexpr auto kAvatarDimensionLimit = 4096;

[[nodiscard]] PendingActionView MakePendingActionView(
		const QString &text,
		const QString &target = {}) {
	auto result = PendingActionView{
		.requestId = u"local-imessage-"_q
			+ QUuid::createUuid().toString(QUuid::WithoutBraces),
		.targetGuid = target,
	};
	if (!text.isEmpty()) {
		result.reply = Message{
			.guid = result.requestId,
			.text = text,
			.replyToGuid = target.toUpper(),
			.date = QDateTime::currentMSecsSinceEpoch(),
			.outgoing = true,
		};
	}
	return result;
}

struct Address {
	QString value;
	bool phone = false;
	bool international = false;

	[[nodiscard]] QString key() const {
		return value.isEmpty()
			? QString()
			: (phone ? (international ? u"p:+"_q : u"p:"_q) : u"a:"_q) + value;
	}
	[[nodiscard]] QString wireValue() const {
		return international ? u"+"_q + value : value;
	}
};

[[nodiscard]] Address NormalizeAddress(const QString &address) {
	const auto raw = address.trimmed().toLower();
	const auto leadingZeros = raw.startsWith(u"00"_q);
	const auto international = leadingZeros || raw.startsWith(u'+');
	auto formatted = raw;
	if (international) {
		static const auto trunk = QRegularExpression(u"\\(\\s*0\\s*\\)"_q);
		formatted.remove(trunk);
	}
	auto digits = QString();
	for (const auto ch : formatted) {
		const auto digit = ch.digitValue();
		if (digit >= 0) {
			digits.append(QChar(ushort(u'0' + digit)));
		} else if (!ch.isSpace()
			&& ch.category() != QChar::Other_Format
			&& !QStringView(u"+-()./").contains(ch)) {
			// Address books often wrap numbers in direction marks.
			return { .value = raw };
		}
	}
	if (leadingZeros) {
		digits.remove(0, 2);
	}
	return {
		.value = std::move(digits),
		.phone = true,
		.international = international,
	};
}

[[nodiscard]] int ContactMatchScore(const Address &a, const Address &b) {
	if (a.phone != b.phone || b.value.isEmpty()) {
		return 0;
	} else if (a.value == b.value) {
		return 2;
	} else if (!a.phone) {
		return 0;
	}
	const auto aLonger = (a.value.size() >= b.value.size());
	const auto &longer = aLonger ? a : b;
	const auto &shorter = aLonger ? b : a;
	if (!shorter.international) {
		const auto national = QStringView(shorter.value).sliced(
			shorter.value.startsWith(u'0') ? 1 : 0);
		const auto prefix = longer.value.size() - national.size();
		if (national.size() >= 7
			&& prefix >= 1
			&& prefix <= 3
			&& longer.value.endsWith(national)) {
			return 1;
		}
	}
	// A country code kept together with the trunk zero, like +46 070...
	return (shorter.value.size() >= kSubscriberDigits
		&& longer.value.endsWith(
			QStringView(shorter.value).right(kSubscriberDigits))) ? 1 : 0;
}

[[nodiscard]] const Contact *FindContact(
		const QString &address,
		const std::vector<Contact> &entries) {
	const auto normalized = NormalizeAddress(address);
	// Two cards with one name are one person for the title.
	const auto same = [](const Contact &a, const Contact &b) {
		return (!a.id.isEmpty() && a.id == b.id)
			|| (!a.name.isEmpty() && a.name == b.name);
	};
	auto best = static_cast<const Contact*>(nullptr);
	auto bestScore = 0;
	for (const auto &entry : entries) {
		auto score = 0;
		for (const auto &candidate : entry.addresses) {
			score = std::max(score, ContactMatchScore(
				normalized,
				NormalizeAddress(candidate)));
			if (score == 2) {
				break;
			}
		}
		if (score > bestScore) {
			best = &entry;
			bestScore = score;
		} else if (best && score == bestScore && !same(*best, entry)) {
			// Two cards share the number. Messages shows a name then, so
			// pick one the same way every time instead of the number.
			if (best->name.isEmpty()
				|| (!entry.name.isEmpty() && entry.name < best->name)) {
				best = &entry;
			}
		}
	}
	return best;
}

[[nodiscard]] QString DirectContact(const Chat &chat) {
	const auto direct = NormalizeAddress(chat.directAddress);
	return (!direct.value.isEmpty() && (direct.phone || direct.value.contains(u'@')))
		? chat.directAddress
		: (chat.participants.size() == 1 ? chat.participants.front() : QString());
}

[[nodiscard]] QImage DecodeAvatar(const QByteArray &bytes) {
	if (bytes.isEmpty() || bytes.size() > kAvatarBytesLimit) {
		return {};
	}
	auto buffer = QBuffer();
	buffer.setData(bytes);
	if (!buffer.open(QIODevice::ReadOnly)) {
		return {};
	}
	auto reader = QImageReader(&buffer);
	reader.setAutoTransform(true);
	const auto size = reader.size();
	if (size.isEmpty()
		|| size.width() > kAvatarDimensionLimit
		|| size.height() > kAvatarDimensionLimit) {
		return {};
	}
	if (size.width() > kAvatarSize || size.height() > kAvatarSize) {
		reader.setScaledSize(size.scaled(kAvatarSize, kAvatarSize, Qt::KeepAspectRatio));
	}
	return reader.read();
}

} // namespace

Workspace::Workspace(Client &client)
: QObject(&client)
, _client(client)
, _incomingPoll([this] { pollIncomingMessages(); })
, _localChatsRefresh([this] { refreshChats(true); }) {
	_chatListChanges.events() | rpl::on_next([=] {
		auto count = 0;
		auto messages = 0;
		for (const auto &chat : _chatList.chats) {
			if (const auto unread = unreadCount(chat)) {
				++count;
				messages += unread;
			}
		}
		_unreadChats = count;
		_unreadMessages = messages;
		prefetchHistories();
	}, _lifetime);
	if (!_client.readsLocally()) {
		return;
	}
	// This Mac's own Messages database needs no server: read it right
	// away and pick up its changes as they land on disk.
	_client.localChanges() | rpl::on_next([=] {
		pollIncomingMessages();
		if (!_localChatsRefresh.isActive()) {
			_localChatsRefresh.callOnce(kLocalChatsRefreshDelay);
		}
	}, _lifetime);
	// Show edits in the address book without waiting for the cache.
	_client.localContactsChanges() | rpl::on_next([=] {
		for (auto &cached : _contacts) {
			cached.expires = 0;
		}
		_serverContactsTried.clear();
		refreshChatContacts();
	}, _lifetime);
	crl::on_main(this, [=] {
		refreshChats(true);
		if (!_incomingPoll.isActive()) {
			_incomingPoll.callEach(kIncomingPollInterval);
		}
		pollIncomingMessages();
	});
}

Workspace::~Workspace() {
	_pendingMacAction.reset();
}

Client &Workspace::client() const {
	return _client;
}

void Workspace::setConnectionSaver(
		std::function<bool(
			const QString &,
			const QString &,
			const QString &)> save) {
	_saveConnection = std::move(save);
}

bool Workspace::configure(
		const QString &url,
		const QString &password,
		bool remember,
		const QString &macHost) {
	const auto host = macHost.trimmed();
	if (!host.isEmpty() && !IsValidMacHost(host)) {
		return false;
	}
	const auto previous = _client.generation();
	const auto previousServer = _client.serverUrl();
	if (!_client.configure(url, password)) {
		return false;
	}
	const auto credentialsChanged = (_client.generation() != previous);
	const auto serverChanged = (_client.serverUrl() != previousServer);
	const auto hostChanged = (_macHost != host);
	_macHost = host;
	if (remember && _saveConnection) {
		_pendingConnectionSave = Connection{
			.url = _client.serverUrl(),
			.password = password,
			.macHost = _macHost,
		};
	} else {
		_pendingConnectionSave.reset();
	}
	if (credentialsChanged || hostChanged) {
		resetMacConnection(!serverChanged);
	}
	if (credentialsChanged) {
		resetTextConnection(!serverChanged);
		resetIncoming(serverChanged);
		resetChatList();
		if (serverChanged) {
			_drafts.clear();
		} else {
			for (auto &draft : _drafts) {
				if (draft.sending) {
					draft.error = Error::SendUnconfirmed;
					draft.sending = false;
				} else if (draft.error == Error::Unauthorized) {
					draft.error = Error::None;
				}
			}
		}
	}
	if (credentialsChanged || hostChanged) {
		_connectionChanges.fire({});
	}
	refreshChats(true);
	if (!_incomingPoll.isActive()) {
		_incomingPoll.callEach(kIncomingPollInterval);
	}
	pollIncomingMessages();
	return true;
}

void Workspace::forgetConnection() {
	_client.clearConfiguration();
	_macHost.clear();
	resetMacConnection(false);
	resetTextConnection(false);
	resetIncoming(true);
	_pendingConnectionSave.reset();
	resetChatList();
	_drafts.clear();
	_connectionChanges.fire({});
	_chatListChanges.fire({});
	if (_client.readsLocally()) {
		refreshChats(true);
		pollIncomingMessages();
	}
}

void Workspace::resetChatList() {
	_chatList = {};
	_historyCache.clear();
	_historyCacheOrder.clear();
	_prefetchContext = nullptr;
	_prefetching = QString();
	_rawChats.clear();
	_contacts.clear();
	_pendingContacts.clear();
	_pendingServerContacts.clear();
	_serverContactsTried.clear();
	_groupAvatars.clear();
	_pendingGroupAvatars.clear();
	_contactsLoading = _groupAvatarLoading = false;
	_serverContactsLoading = false;
	_nextChatsRefresh = 0;
}

void Workspace::resetIncoming(bool serverChanged) {
	_incomingRequest.reset();
	if (serverChanged) {
		_incomingRowId = -1;
		_incomingBaselineDate = 0;
		_incomingGuids.clear();
		_incomingGuidOrder.clear();
	}
	if (!_client.configured()) {
		_incomingPoll.cancel();
	}
}

rpl::producer<IncomingMessage> Workspace::incomingMessages() const {
	return _incomingMessages.events();
}

void Workspace::pollIncomingMessages() {
	if (_incomingRequest || !_client.configured()) {
		return;
	}
	const auto after = _incomingRowId;
	const auto generation = _client.generation();
	_incomingRequest = std::make_unique<QObject>();
	_client.inbox(after, _incomingRequest.get(), [=, this](
			std::vector<InboxMessage> rows,
			Error error) {
		if (_client.generation() != generation) {
			return;
		}
		_incomingRequest.reset();
		if (error == Error::Unauthorized) {
			_incomingPoll.cancel();
		}
		if (error != Error::None) {
			return;
		}
		const auto baseline = (after < 0);
		_incomingRowId = std::max(qint64(0), after);
		std::ranges::sort(rows, {}, &InboxMessage::rowId);
		auto notifications = std::vector<IncomingMessage>();
		for (auto &row : rows) {
			if (row.rowId <= _incomingRowId) {
				continue;
			}
			_incomingRowId = row.rowId;
			if (baseline) {
				_incomingBaselineDate = std::max(
					_incomingBaselineDate,
					row.message.date);
			}
			auto guid = row.message.guid.toUpper();
			if (guid.isEmpty() || _incomingGuids.contains(guid)) {
				continue;
			}
			_incomingGuids.insert(guid);
			_incomingGuidOrder.push_back(std::move(guid));
			if (_incomingGuidOrder.size() > kIncomingGuidLimit) {
				_incomingGuids.remove(_incomingGuidOrder.front());
				_incomingGuidOrder.pop_front();
			}
			if (baseline || !row.incomingContent || row.chatGuid.isEmpty()
				|| row.message.date <= 0 || row.message.date < _incomingBaselineDate) {
				continue;
			}
			const auto chat = std::ranges::find(_chatList.chats, row.chatGuid, &Chat::guid);
			if (chat != _chatList.chats.end() && !chat->title.isEmpty()) {
				row.chatTitle = chat->title;
			}
			notifications.push_back({
				.chatGuid = std::move(row.chatGuid),
				.chatTitle = std::move(row.chatTitle),
				.message = std::move(row.message),
			});
		}
		const auto guard = QPointer(this);
		for (auto &notification : notifications) {
			if (!guard || _client.generation() != generation) {
				break;
			}
			_incomingMessages.fire(std::move(notification));
		}
	});
}

rpl::producer<> Workspace::connectionChanges() const {
	return _connectionChanges.events();
}

QString Workspace::macHost() const {
	return _macHost;
}

bool Workspace::canUseMacActions() const {
	return _client.macActionsLocal()
		|| (_client.serverConfigured()
			&& !_macHost.isEmpty()
			&& MacHelperSupported());
}

bool Workspace::macActionBusy() const {
	return bool(_pendingMacAction);
}

QString Workspace::unconfirmedMacChat() const {
	return _unconfirmedMacChat;
}

const ChatList &Workspace::chatList() const {
	return _chatList;
}

rpl::producer<> Workspace::chatListChanges() const {
	return _chatListChanges.events();
}

int Workspace::unreadCount(const Chat &chat) const {
	if (chat.unreadCount <= 0 || chat.lastMessageOutgoing) {
		return 0;
	}
	const auto seen = _seenDates.value(chat.guid);
	return (seen && seen >= chat.lastMessageDate) ? 0 : chat.unreadCount;
}

rpl::producer<int> Workspace::unreadChatsValue() const {
	return _unreadChats.value();
}

rpl::producer<int> Workspace::unreadMessagesValue() const {
	return _unreadMessages.value();
}

const CachedHistory *Workspace::cachedHistory(const QString &guid) const {
	const auto i = _historyCache.constFind(guid);
	return (i == _historyCache.cend()) ? nullptr : &*i;
}

void Workspace::storeHistory(const QString &guid, CachedHistory history) {
	if (guid.isEmpty()) {
		return;
	}
	auto &messages = history.messages;
	if (messages.size() > size_t(kHistoryCacheMessages)) {
		messages.erase(
			messages.begin(),
			messages.end() - kHistoryCacheMessages);
		history.hasEarlier = true;
	}
	std::erase(_historyCacheOrder, guid);
	_historyCacheOrder.push_back(guid);
	_historyCache[guid] = std::move(history);
	while (_historyCacheOrder.size() > size_t(kHistoryCacheChats)) {
		_historyCache.remove(_historyCacheOrder.front());
		_historyCacheOrder.pop_front();
	}
}

void Workspace::prefetchHistories() {
	if (!_client.readsLocally() || !_prefetching.isEmpty()) {
		return;
	}
	auto newest = std::vector<const Chat*>();
	for (const auto &chat : _chatList.chats) {
		newest.push_back(&chat);
	}
	const auto count = std::min(newest.size(), size_t(kPrefetchChats));
	std::ranges::partial_sort(
		newest,
		newest.begin() + count,
		std::greater<>(),
		[](const Chat *chat) { return chat->lastMessageDate; });
	auto guid = QString();
	for (auto i = size_t(); i != count; ++i) {
		if (!_historyCache.contains(newest[i]->guid)) {
			guid = newest[i]->guid;
			break;
		}
	}
	if (guid.isEmpty()) {
		return;
	}
	if (!_prefetchContext) {
		_prefetchContext = std::make_unique<QObject>();
	}
	_prefetching = guid;
	_client.history(guid, 0, _prefetchContext.get(), [=](
			std::vector<Message> messages,
			Error error) {
		_prefetching = QString();
		if (error != Error::None) {
			return;
		}
		// A chat opened meanwhile has stored its own, newer copy.
		if (!_historyCache.contains(guid)) {
			auto history = CachedHistory{
				.latestLoadedDate = messages.empty()
					? 0
					: messages.front().date,
				.hasEarlier = (messages.size() >= size_t(kHistoryPageSize))
					&& messages.back().date > 0,
			};
			// As the chat keeps them: oldest first, each message once.
			std::ranges::sort(messages, [](const Message &a, const Message &b) {
				return std::tie(a.date, a.guid) < std::tie(b.date, b.guid);
			});
			const auto [first, last] = std::ranges::unique(
				messages,
				std::equal_to<>(),
				&Message::guid);
			messages.erase(first, last);
			history.messages = std::move(messages);
			storeHistory(guid, std::move(history));
		}
		prefetchHistories();
	});
}

void Workspace::markChatSeen(const QString &guid) {
	if (guid.isEmpty()) {
		return;
	}
	const auto chat = std::ranges::find(_chatList.chats, guid, &Chat::guid);
	const auto now = QDateTime::currentMSecsSinceEpoch();
	if (chat == _chatList.chats.end()) {
		_seenDates[guid] = now;
		return;
	}
	const auto was = unreadCount(*chat);
	_seenDates[guid] = std::max(now, chat->lastMessageDate);
	if (was > 0) {
		_chatListChanges.fire({});
	}
}

void Workspace::refreshChats(bool manual) {
	const auto now = crl::now();
	if (!_client.configured()
		|| _chatList.loading
		|| (!manual
			&& (_chatList.error == Error::Unauthorized
				|| _nextChatsRefresh > now))) {
		return;
	}
	_nextChatsRefresh = now + kChatListRefreshInterval;
	_chatList.loading = true;
	_client.chats(this, [this](std::vector<Chat> chats, Error error) {
		_chatList.loading = false;
		_chatList.error = error;
		if (error == Error::None) {
			_rawChats = std::move(chats);
			_chatList.chats = resolvedChats();
			if (_pendingConnectionSave && _saveConnection) {
				const auto pending = *_pendingConnectionSave;
				if (_saveConnection(pending.url, pending.password, pending.macHost)
					&& _pendingConnectionSave == pending) {
					_pendingConnectionSave.reset();
				}
			}
		} else if (error == Error::Unauthorized) {
			_pendingConnectionSave.reset();
		}
		_chatListChanges.fire({});
		if (error == Error::None) {
			refreshChatContacts();
		}
	});
	_chatListChanges.fire({});
}

ContactCard Workspace::contact(const QString &address) const {
	const auto found = _contacts.constFind(NormalizeAddress(address).key());
	return (found == _contacts.cend()) ? ContactCard() : found->card;
}

rpl::producer<> Workspace::contactsChanges() const {
	return _contactsChanges.events();
}

void Workspace::resolveContacts(const std::vector<Message> &messages) {
	auto addresses = QStringList();
	for (const auto &message : messages) {
		if (!message.outgoing && !message.senderAddress.isEmpty()) {
			addresses.push_back(message.senderAddress);
		}
	}
	queueContacts(addresses);
}

void Workspace::queueContacts(const QStringList &addresses) {
	const auto now = crl::now();
	for (const auto &raw : addresses) {
		const auto address = NormalizeAddress(raw);
		const auto key = address.key();
		const auto cached = _contacts.constFind(key);
		if (key.isEmpty()
			|| (cached != _contacts.cend() && cached->expires > now)
			|| _pendingContacts.contains(key)) {
			continue;
		}
		_pendingContacts.insert(key, address.wireValue());
	}
	fetchContacts();
}

void Workspace::fetchContacts() {
	if (_contactsLoading || _pendingContacts.empty() || !_client.configured()) {
		return;
	}
	auto keys = QStringList();
	auto addresses = QStringList();
	for (auto i = _pendingContacts.cbegin()
			; i != _pendingContacts.cend() && keys.size() < kContactBatchSize
			; ++i) {
		keys.push_back(i.key());
		addresses.push_back(i.value());
	}
	_contactsLoading = true;
	_client.contacts(addresses, this, [this, keys](
			std::vector<Contact> entries,
			Error error) {
		const auto now = crl::now();
		_contactsLoading = false;
		if (error != Error::None) {
			for (auto i = _pendingContacts.cbegin(); i != _pendingContacts.cend(); ++i) {
				_contacts[i.key()].expires = now + kContactRetryInterval;
			}
			_pendingContacts.clear();
			return;
		}
		auto decoded = QHash<const Contact*, ContactCard>();
		auto changed = false;
		// The server may name what this Mac's address book did not, as
		// when Telegram has limited Contacts access.
		const auto askServer = _client.readsLocally()
			&& _client.serverConfigured();
		for (const auto &key : keys) {
			const auto address = _pendingContacts.take(key);
			auto &cached = _contacts[key];
			cached.expires = now + kContactLifetime;
			auto card = ContactCard();
			if (const auto entry = FindContact(address, entries)) {
				if (!decoded.contains(entry)) {
					decoded.insert(entry, { entry->name, DecodeAvatar(entry->avatar) });
				}
				card = decoded.value(entry);
			}
			if (card.name.isEmpty() && askServer) {
				if (_serverContactsTried.contains(key)) {
					// Keep what the server named it when the cache expires.
					card = cached.card;
				} else {
					_serverContactsTried.insert(key);
					_pendingServerContacts.insert(key, address);
				}
			}
			if (cached.card.name != card.name || cached.card.avatar != card.avatar) {
				cached.card = std::move(card);
				changed = true;
			}
		}
		if (changed) {
			publishResolvedChats();
			_contactsChanges.fire({});
		}
		fetchContacts();
		fetchServerContacts();
	});
}

void Workspace::fetchServerContacts() {
	if (_serverContactsLoading
		|| _contactsLoading
		|| _pendingServerContacts.empty()
		|| !_client.serverConfigured()) {
		return;
	}
	auto keys = QStringList();
	auto addresses = QStringList();
	for (auto i = _pendingServerContacts.cbegin()
			; i != _pendingServerContacts.cend() && keys.size() < kContactBatchSize
			; ++i) {
		keys.push_back(i.key());
		addresses.push_back(i.value());
	}
	for (const auto &key : keys) {
		_pendingServerContacts.remove(key);
	}
	_serverContactsLoading = true;
	_client.serverContacts(addresses, this, [=, this](
			std::vector<Contact> entries,
			Error error) {
		_serverContactsLoading = false;
		auto named = 0;
		auto changed = false;
		if (error == Error::None) {
			for (auto i = 0; i != keys.size(); ++i) {
				const auto entry = FindContact(addresses[i], entries);
				const auto found = _contacts.find(keys[i]);
				if (!entry || entry->name.isEmpty() || found == _contacts.end()
					|| !found->card.name.isEmpty()) {
					continue;
				}
				++named;
				found->card = { entry->name, DecodeAvatar(entry->avatar) };
				changed = true;
			}
		}
		LOG(("BlueBubbles: the server named %1 of %2 addresses "
			"this Mac's Contacts did not (error %3)."
			).arg(named
			).arg(keys.size()
			).arg(int(error)));
		if (changed) {
			publishResolvedChats();
			_contactsChanges.fire({});
		}
		fetchServerContacts();
	});
}

void Workspace::refreshChatContacts() {
	auto addresses = QStringList();
	for (const auto &chat : _rawChats) {
		if (!chat.isGroup) {
			addresses.push_back(DirectContact(chat));
			continue;
		}
		if (!chat.hasExplicitTitle) {
			addresses.append(chat.participants);
		}
		if (!chat.groupPhotoGuid.isEmpty()
			&& !_groupAvatars.contains(chat.groupPhotoGuid)
			&& !_pendingGroupAvatars.contains(chat.groupPhotoGuid)) {
			_pendingGroupAvatars.insert(chat.groupPhotoGuid, chat.guid);
		}
	}
	queueContacts(addresses);
	fetchGroupAvatar();
}

void Workspace::fetchGroupAvatar() {
	if (_groupAvatarLoading || _pendingGroupAvatars.empty() || !_client.configured()) {
		return;
	}
	const auto item = _pendingGroupAvatars.cbegin();
	const auto photo = item.key();
	_groupAvatarLoading = true;
	_client.groupAvatar(item.value(), this, [this, photo](
			QByteArray data,
			Error error) {
		_groupAvatarLoading = false;
		if (error == Error::Connection || error == Error::Unauthorized) {
			_pendingGroupAvatars.clear();
			return;
		}
		_pendingGroupAvatars.remove(photo);
		_groupAvatars.insert(photo, (error == Error::None)
			? DecodeAvatar(data)
			: QImage());
		publishResolvedChats();
		fetchGroupAvatar();
	});
}

std::vector<Chat> Workspace::resolvedChats() const {
	auto result = _rawChats;
	for (auto &chat : result) {
		if (!chat.isGroup) {
			const auto card = contact(DirectContact(chat));
			chat.avatar = card.avatar;
			if (!card.name.isEmpty()) {
				chat.title = card.name;
			}
			continue;
		}
		chat.avatar = _groupAvatars.value(chat.groupPhotoGuid);
		if (chat.hasExplicitTitle) {
			continue;
		}
		auto names = QStringList();
		auto seen = QSet<QString>();
		auto resolved = false;
		for (const auto &address : chat.participants) {
			const auto key = NormalizeAddress(address).key();
			if (key.isEmpty() || seen.contains(key)) {
				continue;
			}
			seen.insert(key);
			const auto card = contact(address);
			resolved = resolved || !card.name.isEmpty();
			names.push_back(card.name.isEmpty() ? address : card.name);
		}
		if (resolved) {
			chat.title = names.join(u", "_q);
		}
	}
	return result;
}

void Workspace::publishResolvedChats() {
	auto chats = resolvedChats();
	if (_chatList.chats != chats) {
		_chatList.chats = std::move(chats);
		_chatListChanges.fire({});
	}
}

Draft Workspace::draft(const QString &guid) const {
	return _drafts.value(guid);
}

rpl::producer<QString> Workspace::draftChanges() const {
	return _draftChanges.events();
}

rpl::producer<SendUpdate> Workspace::sent() const {
	return _sent.events();
}

rpl::producer<QString> Workspace::macActionFinished() const {
	return _macActionFinished.events();
}

rpl::producer<QString> Workspace::pendingActionsChanges() const {
	return _pendingActionsChanges.events();
}

Error Workspace::macActionError(const QString &chat) const {
	return _macActionErrors.value(chat, Error::None);
}

std::vector<PendingActionView> Workspace::pendingActions(
		const QString &chat) const {
	auto result = std::vector<PendingActionView>();
	for (const auto &pending : _pendingActions) {
		if (pending.chat == chat && pending.observed.isEmpty()) {
			result.push_back(pending.view);
		}
	}
	return result;
}

bool Workspace::reconcilePendingActions(
		const QString &chat,
		std::vector<Message> &history) {
	if (chat.isEmpty() || history.empty()) {
		return false;
	}
	auto changed = false;
	auto confirmedLate = false;
	auto &latest = _historyWatermarks[chat];
	for (auto &row : history) {
		const auto guid = row.guid.toUpper();
		if (row.date > latest.date) {
			latest = { .date = row.date, .guids = {} };
		}
		if (row.date == latest.date) {
			latest.guids.insert(guid);
		}
		if (row.tapback && _ownMacTapbacks.contains(guid)
			&& (!row.outgoing || row.tapback->actor != u"self"_q)) {
			row.outgoing = true;
			row.tapback->actor = u"self"_q;
			changed = true;
		}
	}
	for (auto &pending : _pendingActions) {
		if (pending.chat != chat
			|| pending.state == PendingActionState::Queued
			|| pending.state == PendingActionState::Failed) {
			continue;
		}
		const auto target = pending.view.targetGuid.toUpper();
		auto match = QString();
		if (pending.view.reply) {
			const auto text = ComparableSentText(pending.view.reply->text);
			for (const auto &row : history) {
				if (!row.outgoing || row.tapback) {
					continue;
				}
				const auto guid = row.guid.toUpper();
				const auto expected = !pending.receipt.isEmpty()
					? guid == pending.receipt
					: (row.replyToGuid.toUpper() == target
						&& (pending.isMacAction() || row.attachments.empty())
						&& ComparableSentText(row.text) == text
						&& row.date >= pending.before.date
						&& !pending.before.guids.contains(guid)
						&& (guid == pending.observed || !_observedOutgoingMessages.contains(guid)));
				if (expected) {
					match = guid;
					_observedOutgoingMessages.insert(guid);
					break;
				}
			}
		} else {
			const Message *active = nullptr;
			for (const auto &row : history) {
				if (!row.tapback || !row.outgoing || row.tapback->part != 0
					|| row.tapback->parentGuid.toUpper() != target) {
					continue;
				}
				if (!row.tapback->removed) {
					active = &row;
				} else if (active && active->tapback->kind == row.tapback->kind) {
					active = nullptr;
				}
				if (!pending.receipt.isEmpty() && row.guid.toUpper() == pending.receipt) {
					match = pending.receipt;
					break;
				}
			}
			if (pending.receipt.isEmpty()
				&& active && active->tapback->kind == pending.view.reaction) {
				match = active->guid.toUpper();
			}
		}
		if (!match.isEmpty() && pending.observed != match) {
			pending.observed = std::move(match);
			changed = true;
		}
		// A text whose send was not confirmed but now shows in the
		// history did go out, so it needs no check by the user.
		if (!pending.isMacAction()
			&& pending.state == PendingActionState::Unconfirmed
			&& !pending.observed.isEmpty()) {
			pending.state = PendingActionState::Confirmed;
			pending.receipt = pending.observed;
			pending.view.error = Error::None;
			confirmedLate = true;
		}
	}
	std::erase_if(_pendingActions, [&](const PendingAction &pending) {
		return pending.chat == chat
			&& pending.state == PendingActionState::Confirmed
			&& !pending.observed.isEmpty();
	});
	const auto stillUnconfirmed = std::ranges::any_of(
		_pendingActions,
		[&](const PendingAction &pending) {
			return pending.chat == chat
				&& !pending.isMacAction()
				&& pending.state == PendingActionState::Unconfirmed;
		});
	const auto draft = _drafts.find(chat);
	if (confirmedLate
		&& !stillUnconfirmed
		&& draft != _drafts.end()
		&& draft->error == Error::SendUnconfirmed
		&& !draft->sending) {
		draft->error = Error::None;
		changed = true;
		// The section is in the middle of reading its history, so tell
		// it and send what waits only after that.
		const auto guard = QPointer(this);
		crl::on_main([=] {
			if (!guard) {
				return;
			}
			_draftChanges.fire_copy(chat);
			if (guard) {
				dispatchText(chat);
			}
		});
	}
	return changed;
}

void Workspace::setDraftText(const QString &guid, const QString &text) {
	if (guid.isEmpty() || draft(guid).text == text) {
		return;
	}
	_drafts[guid].text = text;
	_draftChanges.fire_copy(guid);
}

void Workspace::setReplyTarget(
		const QString &guid,
		std::optional<ReplyTarget> reply) {
	if (guid.isEmpty() || (reply && reply->guid.isEmpty())) {
		return;
	}
	auto &draft = _drafts[guid];
	if (draft.reply != reply) {
		draft.reply = std::move(reply);
		_draftChanges.fire_copy(guid);
	}
}

void Workspace::send(const QString &guid, const QString &text) {
	if (const auto reply = draft(guid).reply) {
		if (!text.trimmed().isEmpty()) {
			runMacAction({
				.type = MacActionType::Reply,
				.chat = guid,
				.message = reply->guid,
				.text = text,
			});
		}
	} else {
		sendText(guid, text);
	}
}

void Workspace::react(
		const QString &guid,
		const QString &message,
		TapbackKind kind) {
	runMacAction({
		.type = MacActionType::React,
		.chat = guid,
		.message = message,
		.text = {},
		.reaction = kind,
	});
}

void Workspace::runMacAction(MacAction action) {
	const auto chat = action.chat;
	if (chat.isEmpty()
		|| action.message.isEmpty()
		|| !_unconfirmedMacChat.isEmpty()) {
		return;
	}
	auto &draft = _drafts[chat];
	if (draft.sending || draft.error == Error::SendUnconfirmed) {
		return;
	}
	if (!canUseMacActions()) {
		_macActionErrors.insert(chat, Error::MacHelperUnavailable);
		_pendingActionsChanges.fire_copy(chat);
		return;
	}
	auto pending = PendingAction{
		.chat = chat,
		.view = MakePendingActionView(action.text, action.message),
	};
	const auto reply = (action.type == MacActionType::Reply);
	if (reply) {
		pending.reply = std::exchange(draft.reply, std::nullopt);
		draft.text.clear();
	} else {
		pending.view.reaction = action.reaction;
	}
	_pendingActions.push_back(std::move(pending));
	_macActionErrors.remove(chat);
	const auto guard = QPointer(this);
	if (reply) {
		_draftChanges.fire_copy(chat);
	}
	if (guard) {
		_pendingActionsChanges.fire_copy(chat);
	}
	if (guard) {
		dispatchMacAction();
	}
}

void Workspace::dispatchMacAction() {
	if (macActionBusy() || !_unconfirmedMacChat.isEmpty() || !canUseMacActions()) {
		return;
	}
	const auto next = std::ranges::find_if(_pendingActions, [](const auto &entry) {
		return entry.isMacAction() && entry.state == PendingActionState::Queued;
	});
	if (next == _pendingActions.end()) {
		return;
	}
	startPendingAction(*next);
	const auto chat = next->chat;
	const auto requestId = next->view.requestId;
	const auto reply = next->view.reply.has_value();
	auto action = MacAction{
		.type = reply ? MacActionType::Reply : MacActionType::React,
		.chat = chat,
		.message = next->view.targetGuid,
		.text = reply ? next->view.reply->text : QString(),
		.reaction = next->view.reaction.value_or(TapbackKind::Love),
	};
	_pendingMacAction = std::make_shared<PendingMacAction>(
		PendingMacAction{ .chat = chat });
	const auto pendingAction = std::weak_ptr(_pendingMacAction);
	const auto guard = QPointer(this);
	auto finished = [=, this](
			Error error,
			QString receipt) {
		if (pendingAction.expired()) {
			return;
		}
		const auto stale = _pendingMacAction->stale;
		_pendingMacAction.reset();
		const auto found = std::ranges::find_if(_pendingActions, [&](const auto &entry) {
			return entry.view.requestId == requestId;
		});
		if (!stale && found != _pendingActions.end()) {
			if (error == Error::MacActionUnconfirmed) {
				found->state = PendingActionState::Unconfirmed;
				found->view.error = error;
				_unconfirmedMacChat = chat;
				_macActionErrors.insert(chat, error);
			} else if (error == Error::None) {
				found->state = PendingActionState::Confirmed;
				found->receipt = receipt.toUpper();
				if (!found->receipt.isEmpty() && found->view.reaction) {
					_ownMacTapbacks.insert(found->receipt);
				}
				if (!found->receipt.isEmpty() && found->observed != found->receipt) {
					found->observed.clear();
				}
			} else {
				const auto restored = restorePendingMessage(*found);
				if (restored || !found->reply) {
					_pendingActions.erase(found);
				} else {
					found->state = PendingActionState::Failed;
					found->view.error = error;
					found->observed.clear();
				}
				_macActionErrors.insert(chat, error);
				if (restored) {
					_draftChanges.fire_copy(chat);
				}
			}
			if (guard) {
				_pendingActionsChanges.fire_copy(chat);
			}
		}
		if (guard) {
			_macActionFinished.fire_copy(chat);
		}
		if (guard) {
			dispatchMacAction();
		}
	};
	// On this Mac the CLI runs directly against the same Messages the
	// chats are read from; elsewhere the helper runs over SSH.
	if (_client.macActionsLocal()) {
		_client.localMacAction(std::move(action), this, std::move(finished));
	} else {
		RunMacAction(_macHost, std::move(action), this, std::move(finished));
	}
}

void Workspace::startPendingAction(PendingAction &pending) {
	pending.state = PendingActionState::Sending;
	pending.before = _historyWatermarks.value(pending.chat);
	if (!pending.before.date && pending.view.reply) {
		pending.before.date = pending.view.reply->date;
	}
}

bool Workspace::restorePendingMessage(const PendingAction &pending) {
	if (!pending.view.reply) {
		return false;
	}
	auto &draft = _drafts[pending.chat];
	if (!draft.sending && !draft.reply && draft.text.isEmpty()) {
		draft.reply = pending.reply;
		draft.text = pending.view.reply->text;
		return true;
	}
	return false;
}

void Workspace::resetMacAction(const QString &guid) {
	if (guid.isEmpty() || _unconfirmedMacChat != guid) {
		return;
	}
	_unconfirmedMacChat.clear();
	_macActionErrors.remove(guid);
	const auto found = std::ranges::find_if(_pendingActions, [&](const auto &pending) {
		return pending.isMacAction()
			&& pending.chat == guid
			&& pending.state == PendingActionState::Unconfirmed;
	});
	auto restored = false;
	if (found != _pendingActions.end()) {
		if (found->observed.isEmpty()) {
			restored = restorePendingMessage(*found);
		}
		if (!found->reply || !found->observed.isEmpty() || restored) {
			_pendingActions.erase(found);
		} else {
			found->state = PendingActionState::Failed;
		}
	}
	const auto guard = QPointer(this);
	if (restored) {
		_draftChanges.fire_copy(guid);
	}
	if (guard) {
		_pendingActionsChanges.fire_copy(guid);
	}
	if (guard) {
		dispatchMacAction();
	}
}

void Workspace::resetMacConnection(bool keepDrafts) {
	_unconfirmedMacChat.clear();
	_macActionErrors.clear();
	if (keepDrafts) {
		std::erase_if(_pendingActions, [](const PendingAction &pending) {
			return pending.isMacAction()
				&& pending.state == PendingActionState::Unconfirmed;
		});
		for (auto &pending : _pendingActions) {
			if (!pending.isMacAction()) {
				continue;
			}
			if (pending.state == PendingActionState::Queued
				&& pending.reply
				&& !restorePendingMessage(pending)) {
				pending.state = PendingActionState::Failed;
				pending.view.error = Error::MacHelperUnavailable;
			} else if (pending.state == PendingActionState::Sending) {
				pending.state = PendingActionState::Unconfirmed;
				pending.view.error = Error::MacActionUnconfirmed;
			}
		}
		std::erase_if(_pendingActions, [](const PendingAction &pending) {
			return pending.isMacAction() && pending.state == PendingActionState::Queued;
		});
	} else {
		std::erase_if(_pendingActions, [](const PendingAction &pending) {
			return pending.isMacAction();
		});
		_ownMacTapbacks.clear();
	}
	if (_pendingMacAction && !_pendingMacAction->stale) {
		_pendingMacAction->stale = true;
		if (keepDrafts) {
			const auto &chat = _pendingMacAction->chat;
			_macActionErrors.insert(chat, Error::MacActionUnconfirmed);
			_unconfirmedMacChat = chat;
		}
	}
}

void Workspace::sendText(const QString &guid, const QString &text) {
	if (guid.isEmpty()
		|| text.trimmed().isEmpty()
		|| !_client.configured()) {
		return;
	}
	const auto chat = guid;
	auto &draft = _drafts[chat];
	if (draft.sending || draft.error == Error::SendUnconfirmed) {
		return;
	}
	_pendingActions.push_back({
		.chat = chat,
		.view = MakePendingActionView(text),
	});
	draft.text.clear();
	draft.error = Error::None;
	const auto guard = QPointer(this);
	_draftChanges.fire_copy(chat);
	if (guard) {
		_pendingActionsChanges.fire_copy(chat);
	}
	if (guard) {
		dispatchText(chat);
	}
}

void Workspace::dispatchText(const QString &chat) {
	const auto isTextInChat = [&](const PendingAction &pending) {
		return pending.chat == chat && !pending.isMacAction();
	};
	const auto orInFlight = [&](const PendingAction &pending) {
		return isTextInChat(pending) && pending.state == PendingActionState::Sending;
	};
	if (!_client.configured() || std::ranges::any_of(_pendingActions, orInFlight)) {
		return;
	}
	const auto next = std::ranges::find_if(_pendingActions, [&](const auto &pending) {
		return isTextInChat(pending) && pending.state == PendingActionState::Queued;
	});
	if (next == _pendingActions.end()) {
		return;
	}
	auto &draft = _drafts[chat];
	if (draft.sending || draft.error == Error::SendUnconfirmed) {
		return;
	}
	++draft.sendAttempt;
	startPendingAction(*next);
	const auto generation = _client.generation();
	const auto requestId = next->view.requestId;
	const auto text = next->view.reply->text;
	const auto guard = QPointer(this);
	_client.send(chat, text, this, [=, this](Message message, Error error) {
		if (!guard || generation != _client.generation()) {
			return;
		}
		const auto found = std::ranges::find_if(_pendingActions, [&](const auto &entry) {
			return entry.view.requestId == requestId
				&& entry.state == PendingActionState::Sending;
		});
		if (found == _pendingActions.end()) {
			return;
		}
		if (error == Error::None
			&& (message.guid.isEmpty() || !message.outgoing
				|| message.tapback || !message.replyToGuid.isEmpty())) {
			error = Error::SendUnconfirmed;
		}
		_drafts[chat].error = error;
		if (error == Error::None) {
			found->state = PendingActionState::Confirmed;
			found->receipt = message.guid.toUpper();
			if (found->observed != found->receipt) {
				found->observed.clear();
			}
		} else if (error == Error::SendUnconfirmed) {
			markPendingUnconfirmed(*found);
		} else if (restorePendingMessage(*found)) {
			_pendingActions.erase(found);
		} else {
			found->state = PendingActionState::Failed;
			found->view.error = error;
			found->observed.clear();
		}
		_sent.fire({ chat, (error == Error::None) ? std::move(message) : Message() });
		if (guard) {
			_draftChanges.fire_copy(chat);
		}
		if (guard) {
			_pendingActionsChanges.fire_copy(chat);
		}
		if (guard) {
			dispatchText(chat);
		}
	});
}

void Workspace::markPendingUnconfirmed(PendingAction &pending) {
	pending.state = PendingActionState::Unconfirmed;
	pending.view.error = Error::SendUnconfirmed;
	pending.observed.clear();
	_drafts[pending.chat].error = Error::SendUnconfirmed;
}

void Workspace::resetTextConnection(bool keepDrafts) {
	if (!keepDrafts) {
		std::erase_if(_pendingActions, [](const PendingAction &pending) {
			return !pending.isMacAction();
		});
		_historyWatermarks.clear();
		_observedOutgoingMessages.clear();
		return;
	}
	for (auto &pending : _pendingActions) {
		if (!pending.isMacAction() && pending.state == PendingActionState::Sending) {
			markPendingUnconfirmed(pending);
		}
	}
}

bool Workspace::canSendAttachment(const QString &chat) const {
	const auto draft = this->draft(chat);
	return !chat.isEmpty()
		&& (_client.serverConfigured() || _client.readsLocally())
		&& !draft.reply
		&& !draft.sending
		&& draft.error != Error::SendUnconfirmed
		&& std::ranges::none_of(_pendingActions, [&](const PendingAction &pending) {
			return !pending.isMacAction()
				&& pending.chat == chat
				&& (pending.state == PendingActionState::Queued
					|| pending.state == PendingActionState::Sending);
		});
}

void Workspace::sendAttachment(const QString &guid, const QString &localPath) {
	if (localPath.isEmpty() || !canSendAttachment(guid)) {
		return;
	}
	const auto chat = guid;
	auto &draft = _drafts[chat];
	draft.error = Error::None;
	draft.sending = true;
	++draft.sendAttempt;
	const auto guard = QPointer(this);
	_client.sendAttachment(chat, localPath, this, [=, this](
			Message message,
			Error error) {
		auto &pending = _drafts[chat];
		pending.sending = false;
		pending.error = error;
		_draftChanges.fire_copy(chat);
		if (guard) {
			_sent.fire({ chat, std::move(message) });
		}
	});
	if (guard) {
		_draftChanges.fire_copy(chat);
	}
}

void Workspace::confirmHistoryRefresh(const QString &guid, quint64 attempt) {
	const auto i = _drafts.find(guid);
	if (attempt
		&& i != _drafts.end()
		&& i->error == Error::SendUnconfirmed
		&& i->sendAttempt == attempt) {
		const auto chat = guid;
		i->error = Error::None;
		const auto found = std::ranges::find_if(_pendingActions, [&](const auto &entry) {
			return !entry.isMacAction()
				&& entry.chat == chat
				&& entry.state == PendingActionState::Unconfirmed;
		});
		if (found != _pendingActions.end()) {
			if (restorePendingMessage(*found)) {
				_pendingActions.erase(found);
			} else {
				found->state = PendingActionState::Failed;
			}
		}
		const auto guard = QPointer(this);
		_draftChanges.fire_copy(chat);
		if (guard) {
			_pendingActionsChanges.fire_copy(chat);
		}
		if (guard) {
			dispatchText(chat);
		}
	}
}

Workspace &GetWorkspace(Client &client) {
	static auto workspace = QPointer<Workspace>();
	if (!workspace) {
		workspace = new Workspace(client);
	}
	return *workspace;
}

} // namespace BlueBubbles
