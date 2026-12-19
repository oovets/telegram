/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "bluebubbles/bluebubbles_client.h"
#include "ui/rp_widget.h"

#include <QtCore/QHash>
#include <QtGui/QImage>

namespace BlueBubbles {

class Sidebar final : public Ui::RpWidget {
public:
	Sidebar(
		QWidget *parent,
		Fn<void(QString, QString)> open,
		Fn<void(int, int)> scrollTo);

	void setChats(const std::vector<Chat> &chats, bool showEmpty);
	void setActiveChat(QString guid);
	void setSectionShown(bool shown);
	// In list mode the chats fill the column on their own, without the
	// heading row that folds them away.
	void setListMode(bool list);

	[[nodiscard]] QAccessible::Role accessibilityRole() override;
	[[nodiscard]] QString accessibilityName() override;
	[[nodiscard]] int accessibilityChildCount() const override;
	[[nodiscard]] QString accessibilityChildName(int index) const override;
	[[nodiscard]] QAccessible::State accessibilityChildState(
		int index) const override;
	[[nodiscard]] QAccessible::Role accessibilityChildRoleAt(
		int index) const override;
	[[nodiscard]] QRect accessibilityChildRect(int index) const override;
	[[nodiscard]] bool accessibilityChildSupportsActions(
		int index) const override;
	[[nodiscard]] quintptr accessibilityChildIdentity(int index) const override;
	[[nodiscard]] int accessibilityChildIndexByIdentity(
		quintptr identity) const override;
	void accessibilityChildSetFocus(quintptr identity) override;
	void accessibilityChildActivate(quintptr identity) override;
	void accessibilityChildShowMenu(quintptr identity) override;

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void enterEventHook(QEnterEvent *e) override;
	void leaveEventHook(QEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void keyPressEvent(QKeyEvent *e) override;
	void focusInEvent(QFocusEvent *e) override;
	void focusOutEvent(QFocusEvent *e) override;

private:
	struct Avatar {
		qint64 sourceKey = 0;
		QImage image;
	};

	void paintHeading(QPainter &p) const;
	void paintRow(QPainter &p, int index) const;
	void paintAvatar(QPainter &p, const Chat &chat, QRect rect) const;
	[[nodiscard]] int headerHeight() const;
	[[nodiscard]] bool expanded() const;
	void setHovered(int index);
	void setCurrent(int index);
	void activate(int index);
	[[nodiscard]] int rowAt(QPoint position) const;
	[[nodiscard]] int findChat(const QString &guid) const;
	[[nodiscard]] QRect rowRect(int index) const;
	[[nodiscard]] bool rowOver(int index) const;

	const Fn<void(QString, QString)> _open;
	const Fn<void(int, int)> _scrollTo;
	std::vector<Chat> _chats;
	mutable QHash<QString, Avatar> _avatars;
	QHash<QString, quintptr> _chatIdentities;
	quintptr _nextChatIdentity;
	QString _active;
	QString _pressedGuid;
	int _hovered = -1;
	int _current = 0;
	bool _pressedHeading = false;
	bool _sectionShown = false;
	bool _expanded = true;
	bool _listMode = false;
	bool _showEmpty = false;

};

} // namespace BlueBubbles
