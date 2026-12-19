/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <memory>

namespace Window {
class SectionMemento;
} // namespace Window

namespace BlueBubbles {

[[nodiscard]] std::shared_ptr<Window::SectionMemento> MakeSection(
	QString chatGuid = {},
	QString title = {});

} // namespace BlueBubbles
