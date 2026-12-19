/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <optional>
#include <vector>

class QJsonObject;

namespace BlueBubbles {

struct Message;

enum class TapbackKind : uchar {
	Love,
	Like,
	Dislike,
	Laugh,
	Emphasize,
	Question,
	Custom,
};

struct TapbackEvent {
	QString parentGuid;
	QString actor;
	qint64 rowId = 0;
	int part = 0;
	TapbackKind kind = TapbackKind::Love;
	bool removed = false;
	QString emoji;

	friend bool operator==(const TapbackEvent &, const TapbackEvent &) = default;
};

struct TapbackCount {
	TapbackKind kind = TapbackKind::Love;
	int count = 0;
	bool own = false;
	QString emoji;

	friend bool operator==(const TapbackCount &, const TapbackCount &) = default;
};

[[nodiscard]] std::optional<TapbackEvent> ParseTapback(const QJsonObject &value);
[[nodiscard]] QString TapbackEmoji(const TapbackCount &reaction);
[[nodiscard]] std::vector<Message> ApplyTapbacks(
	const std::vector<Message> &messages);

} // namespace BlueBubbles
