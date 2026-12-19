/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_reactions.h"

#include "bluebubbles/bluebubbles_client.h"

#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QTextBoundaryFinder>

#include <algorithm>
#include <array>
#include <map>
#include <tuple>
#include <utility>

namespace BlueBubbles {
namespace {

constexpr auto kTapbackNames = std::array{
	QStringView(u"love"),
	QStringView(u"like"),
	QStringView(u"dislike"),
	QStringView(u"laugh"),
	QStringView(u"emphasize"),
	QStringView(u"question"),
	QStringView(u"emoji"),
};

[[nodiscard]] QString ReactionGlyph(const QString &value) {
	const auto emoji = value.trimmed();
	if (emoji.isEmpty() || emoji.size() > 64) {
		return {};
	}
	auto boundary = QTextBoundaryFinder(QTextBoundaryFinder::Grapheme, emoji);
	const auto codepoints = emoji.toUcs4();
	const auto symbol = std::ranges::any_of(codepoints, [](char32_t code) {
		return code != QChar::ObjectReplacementCharacter
			&& code != QChar::ReplacementCharacter
			&& QChar::category(code) == QChar::Symbol_Other;
	});
	const auto emojiSequence = codepoints.size() > 1
		&& (codepoints.back() == 0xFE0F || codepoints.back() == 0x20E3);
	return ((symbol || emojiSequence)
		&& boundary.toNextBoundary() == emoji.size())
		? emoji
		: QString();
}

[[nodiscard]] bool CollectSummaryEmoji(QStringView text, QString &emoji) {
	auto boundary = QTextBoundaryFinder(QTextBoundaryFinder::Grapheme, text);
	for (auto start = qsizetype(0); start < text.size();) {
		const auto end = boundary.toNextBoundary();
		if (end <= start) {
			break;
		}
		auto glyph = ReactionGlyph(text.sliced(start, end - start).toString());
		if (!glyph.isEmpty()) {
			if (!emoji.isEmpty()) {
				return false;
			}
			emoji = std::move(glyph);
		}
		start = end;
	}
	return true;
}

[[nodiscard]] QString EmojiFromSummary(QString text, bool removed) {
	// Match the text normalization used when rendering a regular message.
	text.remove(QChar::ObjectReplacementCharacter);
	const auto summary = QStringView(text).trimmed();
	if (auto glyph = ReactionGlyph(summary.toString()); !glyph.isEmpty()) {
		return glyph;
	}
	const auto verb = removed ? u"Removed "_q : u"Reacted "_q;
	if (summary.startsWith(verb, Qt::CaseInsensitive)) {
		auto rest = summary.sliced(verb.size());
		if (!removed && rest.startsWith(u"with "_q, Qt::CaseInsensitive)) {
			rest = rest.sliced(5);
		}
		const auto end = rest.indexOf(removed ? u" from "_q : u" to "_q);
		const auto candidate = (end >= 0) ? rest.first(end) : rest;
		if (auto glyph = ReactionGlyph(candidate.toString()); !glyph.isEmpty()) {
			return glyph;
		}
	}

	// The message being reacted to can contain emoji of its own.
	constexpr auto kClauseLength = qsizetype(128);
	const auto prefix = summary.first(std::min(summary.size(), kClauseLength));
	const auto openings = QStringView(u"\"“”„«»「『");
	const auto closings = QStringView(u"\"””“»«」』");
	const auto quote = std::ranges::find_if(prefix, [&](QChar ch) {
		return openings.contains(ch);
	});
	if (quote == prefix.end()) {
		return {};
	}
	auto result = QString();
	const auto start = quote - prefix.begin();
	if (!CollectSummaryEmoji(prefix.first(start), result)) {
		return {};
	}
	const auto end = summary.lastIndexOf(closings.at(openings.indexOf(*quote)));
	if (end > start) {
		const auto suffix = summary.sliced(end + 1);
		if (suffix.size() <= kClauseLength && !CollectSummaryEmoji(suffix, result)) {
			return {};
		}
	}
	return result;
}

[[nodiscard]] QString CustomEmoji(
		const QJsonObject &value,
		QString emoji,
		bool removed) {
	const auto field = value.value(u"associatedMessageEmoji"_q).toString();
	if (auto structured = ReactionGlyph(field); !structured.isEmpty()) {
		return structured;
	}
	if (!emoji.isEmpty()) {
		return emoji;
	}
	const auto text = value.value(u"text"_q).toString();
	if (auto glyph = EmojiFromSummary(text, removed); !glyph.isEmpty()) {
		return glyph;
	}
	const auto attributed = value.value(u"attributedBody"_q);
	const auto read = [&](const QJsonObject &body) {
		return EmojiFromSummary(body.value(u"string"_q).toString(), removed);
	};
	if (attributed.isObject()) {
		return read(attributed.toObject());
	}
	for (const auto &part : attributed.toArray()) {
		if (auto glyph = read(part.toObject()); !glyph.isEmpty()) {
			return glyph;
		}
	}
	return {};
}

[[nodiscard]] QString TapbackActor(const QJsonObject &value) {
	if (value.value(u"isFromMe"_q).toBool()) {
		return u"self"_q;
	}
	const auto handle = value.value(u"handle"_q).toObject();
	const auto id = value.value(u"handleId"_q).toInteger(
		handle.value(u"originalROWID"_q).toInteger());
	if (id > 0) {
		return u"id:"_q + QString::number(id);
	}
	const auto address = handle.value(u"address"_q).toString().trimmed();
	return address.isEmpty()
		? u"event:"_q + value.value(u"guid"_q).toString()
		: u"address:"_q + address.toCaseFolded();
}

} // namespace

std::optional<TapbackEvent> ParseTapback(const QJsonObject &value) {
	const auto type = value.value(u"associatedMessageType"_q);
	const auto name = type.toString();
	const auto code = type.toInt(name.toInt());
	const auto negative = name.startsWith(u'-');
	const auto removed = (code >= 3000 && code <= 3006) || negative;
	const auto number = (code >= 2000 && code <= 2006)
		? (code - 2000)
		: (code >= 3000 && code <= 3006)
		? (code - 3000)
		: -1;
	const auto token = QStringView(name).sliced(negative ? 1 : 0);
	const auto named = std::ranges::find(kTapbackNames, token);
	auto kind = (named != kTapbackNames.end())
		? int(named - kTapbackNames.begin())
		: number;
	auto emoji = QString();
	if (kind < 0) {
		emoji = ReactionGlyph(token.toString());
		if (emoji.isEmpty()) {
			return std::nullopt;
		}
		kind = int(TapbackKind::Custom);
	}
	auto parentGuid = value.value(u"associatedMessageGuid"_q).toString();
	auto part = 0;
	if (parentGuid.startsWith(u"p:"_q)) {
		const auto slash = parentGuid.indexOf(u'/', 2);
		auto valid = false;
		if (slash > 2) {
			part = QStringView(parentGuid).sliced(2, slash - 2).toInt(&valid);
		}
		if (!valid || part < 0) {
			return std::nullopt;
		}
		parentGuid = parentGuid.mid(slash + 1);
	} else if (parentGuid.startsWith(u"bp:"_q)) {
		parentGuid = parentGuid.mid(3);
	}
	if (parentGuid.isEmpty() || parentGuid == value.value(u"guid"_q).toString()) {
		return std::nullopt;
	}
	return TapbackEvent{
		.parentGuid = std::move(parentGuid),
		.actor = TapbackActor(value),
		.rowId = value.value(u"originalROWID"_q).toInteger(),
		.part = part,
		.kind = static_cast<TapbackKind>(kind),
		.removed = removed,
		.emoji = (kind == int(TapbackKind::Custom))
			? CustomEmoji(value, std::move(emoji), removed)
			: QString(),
	};
}

QString TapbackEmoji(const TapbackCount &reaction) {
	switch (reaction.kind) {
	case TapbackKind::Love: return u"❤️"_q;
	case TapbackKind::Like: return u"👍"_q;
	case TapbackKind::Dislike: return u"👎"_q;
	case TapbackKind::Laugh: return u"😂"_q;
	case TapbackKind::Emphasize: return u"‼️"_q;
	case TapbackKind::Question: return u"❓"_q;
	case TapbackKind::Custom:
		return reaction.emoji.isEmpty() ? u"⋯"_q : reaction.emoji;
	}
	return {};
}

std::vector<Message> ApplyTapbacks(const std::vector<Message> &messages) {
	auto uniqueEvents = QHash<QString, const Message*>();
	for (const auto &message : messages) {
		if (message.tapback) {
			uniqueEvents.insert(message.guid, &message);
		}
	}
	auto events = std::vector<const Message*>();
	events.reserve(uniqueEvents.size());
	for (const auto event : uniqueEvents) {
		events.push_back(event);
	}
	std::ranges::sort(events, [](const Message *a, const Message *b) {
		return std::tie(a->date, a->tapback->rowId, a->guid)
			< std::tie(b->date, b->tapback->rowId, b->guid);
	});
	using Target = std::tuple<QString, QString, int>;
	auto active = std::map<Target, const Message*>();
	for (const auto message : events) {
		const auto &tapback = *message->tapback;
		auto target = Target(tapback.parentGuid.toUpper(), tapback.actor, tapback.part);
		if (!tapback.removed) {
			active.insert_or_assign(std::move(target), message);
		} else if (const auto found = active.find(target); found != active.end()) {
			const auto &previous = *found->second->tapback;
			if (previous.kind == tapback.kind
				&& (previous.emoji == tapback.emoji
					|| previous.emoji.isEmpty()
					|| tapback.emoji.isEmpty())) {
				active.erase(found);
			}
		}
	}
	auto summaries = QHash<QString, std::vector<TapbackCount>>();
	for (const auto &[target, message] : active) {
		const auto &tapback = *message->tapback;
		auto &counts = summaries[std::get<0>(target)];
		const auto count = std::ranges::find_if(counts, [&](const TapbackCount &entry) {
			return entry.kind == tapback.kind && entry.emoji == tapback.emoji;
		});
		if (count == counts.end()) {
			counts.push_back({ tapback.kind, 1, message->outgoing, tapback.emoji });
		} else {
			++count->count;
			count->own = count->own || message->outgoing;
		}
	}
	auto result = std::vector<Message>();
	result.reserve(messages.size() - uniqueEvents.size());
	for (const auto &message : messages) {
		if (!message.tapback) {
			auto &visible = result.emplace_back(message);
			visible.reactions = summaries.take(visible.guid.toUpper());
			std::ranges::sort(visible.reactions, [](const TapbackCount &a, const TapbackCount &b) {
				return std::tie(a.kind, a.emoji) < std::tie(b.kind, b.emoji);
			});
		}
	}
	return result;
}

} // namespace BlueBubbles
