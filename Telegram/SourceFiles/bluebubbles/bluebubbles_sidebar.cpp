/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_sidebar.h"

#include "lang/lang_keys.h"
#include "ui/empty_userpic.h"
#include "ui/image/image_prepare.h"
#include "ui/painter.h"
#include "ui/text/format_values.h"

#include "styles/style_dialogs.h"
#include "styles/style_widgets.h"

#include <QtCore/QDateTime>
#include <QtGui/QAccessible>
#include <QtGui/QCursor>
#include <QtGui/QKeyEvent>

#include <algorithm>
#include <utility>

namespace BlueBubbles {
namespace {

constexpr auto kHeadingIdentity = quintptr(1);
constexpr auto kFirstChatIdentity = kHeadingIdentity + 1;

} // namespace

Sidebar::Sidebar(
	QWidget *parent,
	Fn<void(QString, QString)> open,
	Fn<void(int, int)> scrollTo)
: RpWidget(parent)
, _open(std::move(open))
, _scrollTo(std::move(scrollTo))
, _nextChatIdentity(kFirstChatIdentity) {
	setMouseTracking(true);
	setFocusPolicy(Qt::StrongFocus);
	resizeToWidth(width());
	style::PaletteChanged() | rpl::on_next([=] {
		update();
	}, lifetime());
	tr::lng_bluebubbles_chats() | rpl::on_next([=] {
		accessibilityNameChanged();
		if (_sectionShown) {
			accessibilityChildNameChanged(0);
		}
		update();
	}, lifetime());
}

void Sidebar::setChats(const std::vector<Chat> &chats, bool showEmpty) {
	const auto current = _current
		? _chats[_current - 1].guid
		: QString();
	const auto reordered = !std::ranges::equal(_chats, chats, [](
			const Chat &a,
			const Chat &b) {
		return (a.guid == b.guid) && (a.title == b.title);
	});
	_chats = chats;
	if (reordered) {
		_avatars.clear();
		for (const auto &chat : chats) {
			if (!_chatIdentities.contains(chat.guid)) {
				_chatIdentities.insert(chat.guid, _nextChatIdentity++);
			}
		}
	}
	_showEmpty = showEmpty;
	_current = findChat(current);
	resizeToWidth(width());
	setHovered(underMouse() ? rowAt(mapFromGlobal(QCursor::pos())) : -1);
	update();
	if (reordered && _sectionShown && _expanded) {
		auto event = QAccessibleEvent(this, QAccessible::ObjectReorder);
		QAccessible::updateAccessibility(&event);
	}
}

void Sidebar::setActiveChat(QString guid) {
	if (_active == guid) {
		return;
	}
	const auto was = findChat(_active);
	_active = std::move(guid);
	const auto now = findChat(_active);
	if (!_expanded && !_active.isEmpty()) {
		_expanded = true;
		resizeToWidth(width());
		auto event = QAccessibleEvent(this, QAccessible::ObjectReorder);
		QAccessible::updateAccessibility(&event);
	}
	if (was && _sectionShown && _expanded) {
		update(rowRect(was));
		accessibilityChildSelectionChanged(was);
	}
	if (now && _sectionShown && _expanded) {
		update(rowRect(now));
		accessibilityChildSelectionChanged(now);
	}
}

void Sidebar::setSectionShown(bool shown) {
	if (_sectionShown == shown) {
		return;
	}
	_sectionShown = shown;
	if (!shown) {
		_pressedGuid.clear();
		_pressedHeading = false;
		setHovered(-1);
	}
	resizeToWidth(width());
	setVisible(shown);
}

int Sidebar::resizeGetHeight(int newWidth) {
	if (!_sectionShown || newWidth <= 0) {
		return 0;
	}
	const auto rows = _chats.empty() ? int(_showEmpty) : int(_chats.size());
	return headerHeight()
		+ (expanded() ? st::defaultDialogRow.height * rows : 0);
}

void Sidebar::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	const auto clip = e->rect();
	p.fillRect(clip, st::dialogsBg);
	const auto header = headerHeight();
	if (header && clip.top() < header) {
		paintHeading(p);
	}
	if (!expanded() || clip.bottom() < header) {
		return;
	} else if (_chats.empty()) {
		if (_showEmpty) {
			const auto &st = st::defaultDialogRow;
			const auto w = std::max(0, width() - st.padding.left()
				- st.padding.right());
			p.setFont(st::dialogsTextFont);
			p.setPen(st::dialogsTextFg);
			Ui::DrawTextLeft(
				p,
				st.padding.left(),
				header + st.nameTop,
				width(),
				st::dialogsTextFont->elided(
					tr::lng_bluebubbles_empty_chats(tr::now),
					w));
		}
		return;
	}
	const auto rowHeight = st::defaultDialogRow.height;
	const auto first = std::max(0, (clip.top() - header) / rowHeight);
	const auto last = std::min(int(_chats.size()) - 1,
		(clip.bottom() - header) / rowHeight);
	for (auto i = first; i <= last; ++i) {
		paintRow(p, i + 1);
	}
}

void Sidebar::paintHeading(QPainter &p) const {
	const auto geometry = rowRect(0);
	if (rowOver(0)) {
		p.fillRect(geometry, st::dialogsBgOver);
	}
	const auto &arrow = st::defaultMenuArrow;
	const auto padding = st::defaultDialogRow.padding.left();
	const auto showTitle = (width() >= st::defaultDialogRow.nameLeft
		+ st::defaultDialogRow.padding.right());
	const auto arrowLeft = showTitle
		? width() - padding - arrow.width()
		: (width() - arrow.width()) / 2;
	const auto top = (geometry.height() - arrow.height()) / 2;
	const auto center = style::rtlrect(arrowLeft, top, arrow.width(), arrow.height(),
		width()).center();
	p.save();
	p.translate(center);
	if (_expanded) {
		p.rotate(st::rtl() ? -90. : 90.);
	}
	arrow.paintInCenter(p, QRect(-arrow.width() / 2, -arrow.height() / 2,
		arrow.width(), arrow.height()));
	p.restore();
	if (showTitle) {
		p.setFont(st::semiboldFont);
		p.setPen(st::dialogsNameFg);
		Ui::DrawTextLeft(
			p,
			padding,
			(geometry.height() - st::semiboldFont->height) / 2,
			width(),
			st::semiboldFont->elided(
				tr::lng_bluebubbles_title(tr::now),
				std::max(0, arrowLeft - padding - st::dialogsDateSkip)));
	}
}

void Sidebar::paintRow(QPainter &p, int index) const {
	const auto &chat = _chats[index - 1];
	const auto geometry = rowRect(index);
	const auto active = (chat.guid == _active);
	const auto over = rowOver(index);
	if (active || over) {
		p.fillRect(geometry, active ? st::dialogsBgActive : st::dialogsBgOver);
	}
	const auto &st = st::defaultDialogRow;
	const auto textWidth = width() - st.nameLeft - st.padding.right();
	const auto narrow = (textWidth <= 0);
	paintAvatar(p, chat, QRect(
		narrow ? (width() - st.photoSize) / 2 : st.padding.left(),
		geometry.y() + st.padding.top(),
		st.photoSize,
		st.photoSize));
	if (narrow) {
		return;
	}
	const auto date = chat.lastMessageDate
		? Ui::FormatDialogsDate(QDateTime::fromMSecsSinceEpoch(chat.lastMessageDate))
		: QString();
	const auto dateWidth = st::dialogsDateFont->width(date);
	const auto showDate = !date.isEmpty() && (dateWidth < (textWidth / 2));
	if (showDate) {
		p.setFont(st::dialogsDateFont);
		p.setPen(active ? st::dialogsDateFgActive
			: over ? st::dialogsDateFgOver : st::dialogsDateFg);
		Ui::DrawTextRight(
			p,
			st.padding.right(),
			geometry.y() + st.nameTop,
			width(),
			date,
			dateWidth);
	}
	p.setFont(st::semiboldFont);
	p.setPen(active ? st::dialogsNameFgActive
		: over ? st::dialogsNameFgOver : st::dialogsNameFg);
	Ui::DrawTextLeft(
		p,
		st.nameLeft,
		geometry.y() + st.nameTop,
		width(),
		st::semiboldFont->elided(chat.title, std::max(0, textWidth
			- (showDate ? dateWidth + st::dialogsDateSkip : 0))));
	auto preview = chat.lastMessageText.simplified();
	if (!preview.isEmpty() && chat.lastMessageOutgoing) {
		preview = tr::lng_from_you(tr::now) + u": "_q + preview;
	}
	auto previewWidth = textWidth;
	if (chat.unreadCount > 0) {
		const auto text = (chat.unreadCount > 99)
			? u"99+"_q
			: QString::number(chat.unreadCount);
		const auto &font = st::dialogsUnreadFont;
		const auto height = st::dialogsUnreadHeight;
		const auto badgeWidth = std::max(
			height,
			font->width(text) + 2 * st::dialogsUnreadPadding);
		const auto badge = QRect(
			width() - st.padding.right() - badgeWidth,
			geometry.y() + st.textTop
				+ (st::dialogsTextFont->height - height) / 2,
			badgeWidth,
			height);
		auto hq = PainterHighQualityEnabler(p);
		p.setPen(Qt::NoPen);
		p.setBrush(active ? st::dialogsUnreadBgActive
			: over ? st::dialogsUnreadBgOver : st::dialogsUnreadBg);
		p.drawRoundedRect(
			style::rtlrect(badge, width()),
			height / 2.,
			height / 2.);
		p.setFont(font);
		p.setPen(active ? st::dialogsUnreadFgActive : st::dialogsUnreadFg);
		p.drawText(
			style::rtlrect(badge, width()),
			Qt::AlignCenter,
			text);
		previewWidth = std::max(
			0,
			textWidth - badgeWidth - st::dialogsDateSkip);
	}
	p.setFont(st::dialogsTextFont);
	p.setPen(active ? st::dialogsTextFgActive
		: over ? st::dialogsTextFgOver : st::dialogsTextFg);
	Ui::DrawTextLeft(
		p,
		st.textLeft,
		geometry.y() + st.textTop,
		width(),
		st::dialogsTextFont->elided(preview, previewWidth));
}

void Sidebar::paintAvatar(QPainter &p, const Chat &chat, QRect rect) const {
	if (chat.avatar.isNull()) {
		_avatars.remove(chat.guid);
		const auto colors = Ui::EmptyUserpic::UserpicColor(
			Ui::EmptyUserpic::ColorIndex(qHash(chat.guid)));
		Ui::EmptyUserpic(colors, chat.title).paintCircle(
			p, rect.x(), rect.y(), width(), rect.width());
		return;
	}
	const auto ratio = style::DevicePixelRatio();
	const auto size = rect.size() * ratio;
	auto &cached = _avatars[chat.guid];
	if (cached.sourceKey != chat.avatar.cacheKey() || cached.image.size() != size) {
		const auto side = std::min(chat.avatar.width(), chat.avatar.height());
		const auto crop = QRect(
			(chat.avatar.width() - side) / 2,
			(chat.avatar.height() - side) / 2,
			side,
			side);
		cached.sourceKey = chat.avatar.cacheKey();
		cached.image = Images::Circle(chat.avatar.copy(crop).scaled(
			size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
		cached.image.setDevicePixelRatio(ratio);
	}
	p.drawImage(style::rtlrect(rect, width()).topLeft(), cached.image);
}

void Sidebar::enterEventHook(QEnterEvent *e) {
	setHovered(rowAt(e->position().toPoint()));
	RpWidget::enterEventHook(e);
}

void Sidebar::leaveEventHook(QEvent *e) {
	setHovered(-1);
	RpWidget::leaveEventHook(e);
}

void Sidebar::mouseMoveEvent(QMouseEvent *e) {
	setHovered(rowAt(e->position().toPoint()));
}

void Sidebar::mousePressEvent(QMouseEvent *e) {
	const auto index = rowAt(e->position().toPoint());
	if (e->button() != Qt::LeftButton || index < 0) {
		e->ignore();
		return;
	}
	_current = index;
	_pressedHeading = !index;
	_pressedGuid = index ? _chats[index - 1].guid : QString();
	setFocus(Qt::MouseFocusReason);
	e->accept();
}

void Sidebar::mouseReleaseEvent(QMouseEvent *e) {
	const auto index = rowAt(e->position().toPoint());
	if (e->button() != Qt::LeftButton) {
		e->ignore();
		return;
	}
	const auto heading = std::exchange(_pressedHeading, false);
	const auto guid = std::exchange(_pressedGuid, QString());
	if ((index == 0 && heading)
		|| (index > 0 && _chats[index - 1].guid == guid)) {
		e->accept();
		activate(index);
	} else {
		e->ignore();
	}
}

void Sidebar::keyPressEvent(QKeyEvent *e) {
	if (!e->modifiers() && (e->key() == Qt::Key_Up || e->key() == Qt::Key_Down)) {
		const auto delta = (e->key() == Qt::Key_Up) ? -1 : 1;
		const auto last = std::max(0, accessibilityChildCount() - 1);
		setCurrent(std::clamp(_current + delta, _listMode ? 1 : 0, last));
		e->accept();
	} else if (!e->modifiers() && (e->key() == Qt::Key_Return
		|| e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space)) {
		e->accept();
		activate(_current);
	} else {
		e->ignore();
	}
}

void Sidebar::focusInEvent(QFocusEvent *e) {
	RpWidget::focusInEvent(e);
	const auto geometry = rowRect(_current);
	update(geometry);
	if (e->reason() == Qt::TabFocusReason
		|| e->reason() == Qt::BacktabFocusReason) {
		_scrollTo(geometry.top(), geometry.bottom() + 1);
	}
}

void Sidebar::focusOutEvent(QFocusEvent *e) {
	RpWidget::focusOutEvent(e);
	update(rowRect(_current));
}

void Sidebar::setHovered(int index) {
	if (_hovered == index) {
		return;
	}
	const auto was = std::exchange(_hovered, index);
	if (was >= 0) {
		update(rowRect(was));
	}
	if (index >= 0) {
		update(rowRect(index));
		setCursor(style::cur_pointer);
	} else {
		unsetCursor();
	}
}

void Sidebar::setCurrent(int index) {
	if (_current == index) {
		return;
	}
	update(rowRect(_current));
	_current = index;
	const auto geometry = rowRect(index);
	update(geometry);
	_scrollTo(geometry.top(), geometry.bottom() + 1);
	accessibilityChildFocused(index);
}

void Sidebar::activate(int index) {
	if (!index && _listMode) {
		return;
	} else if (!index) {
		_expanded = !_expanded;
		_current = 0;
		resizeToWidth(width());
		update();
		auto event = QAccessibleEvent(this, QAccessible::ObjectReorder);
		QAccessible::updateAccessibility(&event);
	} else if (expanded() && index > 0 && index <= int(_chats.size())) {
		const auto &chat = _chats[index - 1];
		const auto open = _open;
		open(chat.guid, chat.title);
	}
}

int Sidebar::rowAt(QPoint position) const {
	if (!rect().contains(position)) {
		return -1;
	}
	const auto y = position.y() - headerHeight();
	if (y < 0) {
		return 0;
	}
	const auto index = y / st::defaultDialogRow.height;
	return (expanded() && index < int(_chats.size())) ? index + 1 : -1;
}

int Sidebar::findChat(const QString &guid) const {
	const auto i = std::ranges::find(_chats, guid, &Chat::guid);
	return (i == _chats.end()) ? 0 : int(i - _chats.begin()) + 1;
}

int Sidebar::headerHeight() const {
	return _listMode ? 0 : st::dialogsImportantBarHeight;
}

bool Sidebar::expanded() const {
	return _listMode || _expanded;
}

void Sidebar::setListMode(bool list) {
	if (_listMode == list) {
		return;
	}
	_listMode = list;
	if (list && !_current && !_chats.empty()) {
		_current = 1;
	}
	resizeToWidth(width());
	update();
	auto event = QAccessibleEvent(this, QAccessible::ObjectReorder);
	QAccessible::updateAccessibility(&event);
}

QRect Sidebar::rowRect(int index) const {
	const auto header = headerHeight();
	const auto rowHeight = st::defaultDialogRow.height;
	return !index
		? QRect(0, 0, width(), header)
		: QRect(0, header + (index - 1) * rowHeight, width(), rowHeight);
}

bool Sidebar::rowOver(int index) const {
	return (_hovered == index) || (hasFocus() && _current == index);
}

QAccessible::Role Sidebar::accessibilityRole() {
	return QAccessible::Role::List;
}

QString Sidebar::accessibilityName() {
	return tr::lng_bluebubbles_chats(tr::now);
}

int Sidebar::accessibilityChildCount() const {
	return _sectionShown ? 1 + (_expanded ? int(_chats.size()) : 0) : 0;
}

QString Sidebar::accessibilityChildName(int index) const {
	if (index < 0 || index >= accessibilityChildCount()) {
		return QString();
	}
	return !index
		? tr::lng_bluebubbles_title(tr::now)
		: _chats[index - 1].title;
}

QAccessible::State Sidebar::accessibilityChildState(int index) const {
	auto result = QAccessible::State();
	if (index < 0 || index >= accessibilityChildCount()) {
		result.invalid = true;
		return result;
	}
	result.focusable = true;
	result.focused = hasFocus() && (_current == index);
	if (!index) {
		result.expandable = true;
		result.expanded = _expanded;
		result.collapsed = !_expanded;
	} else {
		result.selectable = true;
		result.selected = (_chats[index - 1].guid == _active);
	}
	return result;
}

QAccessible::Role Sidebar::accessibilityChildRoleAt(int index) const {
	return index ? QAccessible::Role::ListItem : QAccessible::Role::Button;
}

QRect Sidebar::accessibilityChildRect(int index) const {
	return (index >= 0 && index < accessibilityChildCount())
		? rowRect(index)
		: QRect();
}

bool Sidebar::accessibilityChildSupportsActions(int index) const {
	return (index >= 0 && index < accessibilityChildCount());
}

quintptr Sidebar::accessibilityChildIdentity(int index) const {
	return !accessibilityChildSupportsActions(index)
		? 0
		: !index
		? kHeadingIdentity
		: _chatIdentities.value(_chats[index - 1].guid);
}

int Sidebar::accessibilityChildIndexByIdentity(quintptr identity) const {
	if (!_sectionShown || !identity) {
		return -1;
	} else if (identity == kHeadingIdentity) {
		return 0;
	}
	for (auto i = 1, count = accessibilityChildCount(); i < count; ++i) {
		if (_chatIdentities.value(_chats[i - 1].guid) == identity) {
			return i;
		}
	}
	return -1;
}

void Sidebar::accessibilityChildSetFocus(quintptr identity) {
	const auto index = accessibilityChildIndexByIdentity(identity);
	if (index >= 0) {
		setFocus(Qt::OtherFocusReason);
		if (index == _current) {
			const auto geometry = rowRect(index);
			_scrollTo(geometry.top(), geometry.bottom() + 1);
		} else {
			setCurrent(index);
		}
	}
}

void Sidebar::accessibilityChildActivate(quintptr identity) {
	const auto index = accessibilityChildIndexByIdentity(identity);
	if (index >= 0) {
		activate(index);
	}
}

void Sidebar::accessibilityChildShowMenu(quintptr identity) {
	if (identity == kHeadingIdentity && _sectionShown) {
		activate(0);
	}
}

} // namespace BlueBubbles
