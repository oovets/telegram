/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"

#include <memory>

class QImage;
class QString;
class QTemporaryFile;

namespace Window {
class SessionController;
} // namespace Window

namespace BlueBubbles {

void ShowPhoto(
	not_null<Window::SessionController*> controller,
	QString title,
	QImage image);
void ShowVideo(
	not_null<Window::SessionController*> controller,
	QString title,
	std::shared_ptr<QTemporaryFile> file);

} // namespace BlueBubbles
