/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_section.h"

#include "base/timer.h"
#include "bluebubbles/bluebubbles_media_view.h"
#include "bluebubbles/bluebubbles_reactions.h"
#include "bluebubbles/bluebubbles_workspace.h"
#include "chat_helpers/emoji_suggestions_widget.h"
#include "chat_helpers/message_field.h"
#include "chat_helpers/tabbed_panel.h"
#include "chat_helpers/tabbed_selector.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "core/file_utilities.h"
#include "lang/lang_keys.h"
#include "ui/boxes/confirm_box.h"
#include "ui/cached_round_corners.h"
#include "ui/chat/chat_style.h"
#include "ui/chat/chat_theme.h"
#include "ui/chat/message_bubble.h"
#include "ui/controls/emoji_button.h"
#include "ui/controls/send_button.h"
#include "ui/emoji_config.h"
#include "ui/image/image_prepare.h"
#include "ui/layers/generic_box.h"
#include "ui/text/text.h"
#include "ui/text/text_entity.h"
#include "ui/text/text_options.h"
#include "ui/ui_utility.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/fields/password_input.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/widgets/scroll_area.h"
#include "window/section_memento.h"
#include "window/section_widget.h"
#include "window/window_controller.h"
#include "mainwindow.h"
#include "mainwidget.h"
#include "window/window_session_controller.h"

#include <QtCore/QCache>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QLocale>
#include <QtCore/QMimeDatabase>
#include <QtCore/QSaveFile>
#include <QtCore/QSet>
#include <QtCore/QTemporaryFile>
#include <QtGui/QContextMenuEvent>
#include <QtGui/QPainter>
#include <QtGui/QPaintEvent>
#include <QtGui/QPainterPath>
#include <QtGui/QShowEvent>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLayout>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollBar>

#include <algorithm>
#include <array>
#include <limits>
#include <tuple>

#include "styles/style_bluebubbles_section.h"
#include "styles/style_chat.h"
#include "styles/style_chat_helpers.h"
#include "styles/style_info.h"
#include "styles/style_menu_icons.h"
#include "styles/style_widgets.h"

namespace BlueBubbles {
namespace {

constexpr auto kPollInterval = 10 * crl::time(1000);
constexpr auto kThumbnailCacheBytes = 32 * 1024 * 1024;
constexpr auto kThumbnailRequests = 3;
constexpr auto kSaveChunkSize = 1024 * 1024;
constexpr auto kMaximumPhotoSize = QSize(2048, 2048);

// Every chat opens a new section, so the thumbnails it shows are kept
// for all of them.
[[nodiscard]] QCache<QString, QImage> &SharedThumbnails() {
	static auto result = QCache<QString, QImage>(kThumbnailCacheBytes);
	return result;
}

QString ErrorText(Error error) {
	switch (error) {
	case Error::None: return {};
	case Error::Unauthorized:
		return tr::lng_bluebubbles_unauthorized(tr::now);
	case Error::Connection:
		return tr::lng_bluebubbles_connection_failed(tr::now);
	case Error::Server:
		return tr::lng_bluebubbles_server_error(tr::now);
	case Error::SendUnconfirmed:
		return tr::lng_bluebubbles_send_unconfirmed(tr::now);
	case Error::MacHelperUnavailable:
		return u"Could not use the Mac iMessage helper."_q;
	case Error::MacActionUnconfirmed:
		return u"The iMessage action could not be confirmed. "_q
			+ u"Check Messages before trying again."_q;
	case Error::MessagesAccess:
		return u"Telegram may not control Messages. Allow it in "_q
			+ u"System Settings > Privacy & Security > Accessibility "_q
			+ u"and Automation, then try again."_q;
	}
	Unexpected("BlueBubbles error.");
}

QLabel *MakeLabel(QWidget *parent, bool wrap = false) {
	auto result = new QLabel(parent);
	result->setTextFormat(Qt::PlainText);
	result->setWordWrap(wrap);
	return result;
}

void SetLabelColor(not_null<QLabel*> label, QColor color) {
	auto palette = label->palette();
	palette.setColor(QPalette::WindowText, color);
	label->setPalette(palette);
}

void SetSectionChildVisible(not_null<QWidget*> widget, bool visible) {
	if (visible
		&& widget->parentWidget()->isVisible()
		&& !widget->isVisible()
		&& !widget->isHidden()) {
		// A capture can clear actual visibility while leaving show() a no-op.
		widget->hide();
	}
	widget->setVisible(visible);
}

QPixmap AvatarPixmap(const QImage &image, int size) {
	const auto factor = style::DevicePixelRatio();
	const auto side = size * factor;
	auto scaled = image.scaled(
		QSize(side, side),
		Qt::KeepAspectRatioByExpanding,
		Qt::SmoothTransformation);
	auto center = QRect(0, 0, side, side);
	center.moveCenter(scaled.rect().center());
	auto result = QPixmap::fromImage(Images::Circle(scaled.copy(center)));
	result.setDevicePixelRatio(factor);
	return result;
}

QUrl WebUrl(const QString &text) {
	const auto url = QUrl(text, QUrl::StrictMode);
	const auto result = url.isRelative()
		? QUrl(u"https://"_q + text, QUrl::StrictMode)
		: url;
	return (result.isValid()
		&& (result.scheme() == u"http"_q || result.scheme() == u"https"_q)
		&& !result.host().isEmpty()
		&& result.userInfo().isEmpty()) ? result : QUrl();
}

QUrl SetupMessageText(not_null<Ui::FlatLabel*> label, const QString &text) {
	const auto parsed = TextUtilities::ParseEntities(text, TextParseLinks);
	auto body = TextWithEntities{ .text = text };
	auto first = QUrl();
	for (const auto &entity : parsed.entities) {
		if (entity.type() != EntityType::Url) {
			continue;
		}
		const auto link = text.mid(entity.offset(), entity.length());
		const auto url = WebUrl(link);
		if (url.isEmpty()) {
			continue;
		}
		if (first.isEmpty()) {
			first = url;
		}
		body.entities.emplace_back(
			EntityType::CustomUrl,
			entity.offset(),
			entity.length(),
			url.toString(QUrl::FullyEncoded));
	}
	label->setMarkedText(body);
	label->setSelectable(true);
	if (!first.isEmpty()) {
		label->setClickHandlerFilter([](
				const ClickHandlerPtr &link,
				Qt::MouseButton button) {
			if (const auto url = WebUrl(link->url());
				button == Qt::LeftButton && !url.isEmpty()) {
				File::OpenUrl(url.toString(QUrl::FullyEncoded));
			}
			return false;
		});
	}
	return first;
}

enum class AttachmentType {
	Image,
	Video,
	File,
};

AttachmentType TypeOf(const Attachment &attachment) {
	const auto mime = attachment.mimeType.isEmpty()
		? QMimeDatabase().mimeTypeForFile(
			attachment.fileName,
			QMimeDatabase::MatchExtension).name()
		: attachment.mimeType;
	return mime.startsWith(u"image/"_q, Qt::CaseInsensitive)
		? AttachmentType::Image
		: mime.startsWith(u"video/"_q, Qt::CaseInsensitive)
		? AttachmentType::Video
		: AttachmentType::File;
}

QString AttachmentTitle(const Attachment &attachment) {
	if (!attachment.fileName.isEmpty()) {
		return QFileInfo(attachment.fileName).fileName();
	}
	switch (TypeOf(attachment)) {
	case AttachmentType::Image: return tr::lng_attach_photo(tr::now);
	case AttachmentType::Video: return tr::lng_media_video(tr::now);
	case AttachmentType::File: return tr::lng_attach_file(tr::now);
	}
	Unexpected("BlueBubbles attachment type.");
}

bool SaveAttachment(const QString &source, const QString &destination) {
	auto input = QFile(source);
	auto output = QSaveFile(destination);
	if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly)) {
		return false;
	}
	while (!input.atEnd()) {
		const auto data = input.read(kSaveChunkSize);
		if (data.isEmpty() || output.write(data) != data.size()) {
			return false;
		}
	}
	return output.commit();
}

void ReadAttachmentImage(
		std::shared_ptr<QTemporaryFile> file,
		QSize maximum,
		Fn<void(QImage)> done) {
	const auto path = file->fileName();
	crl::async([file = std::move(file), path, maximum, done = std::move(done)]() mutable {
		auto result = Images::Read({
			.path = path,
			.maxSize = maximum,
		});
		crl::on_main([file = std::move(file), image = std::move(result.image),
				done = std::move(done)]() mutable {
			file.reset();
			done(std::move(image));
		});
	});
}

class AttachmentTile final : public Ui::RippleButton {
public:
	AttachmentTile(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		Attachment data,
		bool outgoing);

	QSize sizeHint() const override;
	const Attachment &attachment() const;
	bool needsThumbnail() const;
	void setImage(QImage image);
	QString accessibilityName() override;

protected:
	void paintEvent(QPaintEvent *e) override;

private:
	const not_null<const Ui::ChatStyle*> _style;
	const Attachment _data;
	const AttachmentType _type;
	const bool _outgoing;
	const QString _title;
	QImage _image;

};

AttachmentTile::AttachmentTile(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		Attachment data,
		bool outgoing)
: RippleButton(parent, st::defaultRippleAnimation)
, _style(style)
, _data(std::move(data))
, _type(TypeOf(_data))
, _outgoing(outgoing)
, _title(AttachmentTitle(_data)) {
	setPointerCursor(true);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	setFixedHeight(sizeHint().height());
	setMaximumWidth(st::blueBubblesMediaSize.width());
	setToolTip(_title);
}

QSize AttachmentTile::sizeHint() const {
	if (_type == AttachmentType::File) {
		return { st::blueBubblesMediaSize.width(), st::blueBubblesFileHeight };
	} else if (_data.width > 0 && _data.height > 0) {
		const auto aspect = QSize(_data.width, _data.height).scaled(
			st::blueBubblesMediaSize,
			Qt::KeepAspectRatio);
		return { st::blueBubblesMediaSize.width(), std::max(
			aspect.height(),
			st::blueBubblesFileHeight) };
	}
	return st::blueBubblesMediaSize;
}

const Attachment &AttachmentTile::attachment() const {
	return _data;
}

bool AttachmentTile::needsThumbnail() const {
	return _type == AttachmentType::Image && _image.isNull();
}

void AttachmentTile::setImage(QImage image) {
	_image = std::move(image);
	update();
}

QString AttachmentTile::accessibilityName() {
	return _title;
}

void AttachmentTile::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	p.setRenderHint(QPainter::Antialiasing);
	auto clip = QPainterPath();
	clip.addRoundedRect(
		QRectF(rect()),
		st::blueBubblesMediaRadius,
		st::blueBubblesMediaRadius);
	p.setClipPath(clip);
	const auto &colors = _style->messageStyle(_outgoing, false);
	const auto fill = QColor(colors.msgReplyBarColor->c);
	auto background = fill;
	background.setAlphaF(0.13);
	p.fillRect(rect(), background);
	if (!_image.isNull()) {
		auto target = QRect(QPoint(), _image.size().scaled(
			size(),
			Qt::KeepAspectRatio));
		target.moveCenter(rect().center());
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.drawImage(target, _image);
	} else {
		const auto &icon = (_type == AttachmentType::Video)
			? colors.historyFilePlay
			: colors.historyFileDownload;
		const auto inner = rect().marginsRemoved(st::msgPadding);
		icon.paint(p, inner.left(), (height() - icon.height()) / 2, width());
		const auto area = inner.marginsRemoved(
			QMargins(icon.width() + st::blueBubblesSpacing, 0, 0, 0));
		p.setPen(colors.historyTextFg->c);
		p.setFont(st::msgNameFont->f);
		p.drawText(area, Qt::AlignVCenter | Qt::AlignLeading,
			p.fontMetrics().elidedText(_title, Qt::ElideMiddle, area.width()));
	}
	paintRipple(p, 0, 0);
}

void PaintPreviewBackground(
		QPainter &p,
		QRect rect,
		const QColor &accent) {
	auto background = accent;
	background.setAlphaF(0.1);
	p.fillRect(rect, background);
	const auto width = st::blueBubblesLinkBarWidth;
	p.fillRect(style::rtlrect(QRect(0, 0, width, rect.height()), rect.width()), accent);
}

class LinkCard final : public Ui::RippleButton {
public:
	LinkCard(
			QWidget *parent,
			const QUrl &url,
			const QString &title,
			const QString &description,
			const Ui::MessageStyle &colors)
	: RippleButton(parent, st::defaultRippleAnimation)
	, _accent(colors.msgReplyBarColor->c)
	, _host(url.host()) {
		setPointerCursor(true);
		setToolTip(url.toDisplayString());
		setClickedCallback([url] { File::OpenUrl(url.toString(QUrl::FullyEncoded)); });
		auto layout = new QVBoxLayout(this);
		layout->setContentsMargins(st::blueBubblesLinkMargins);
		layout->setSpacing(st::blueBubblesBubbleSpacing);
		const auto addLine = [&](const QString &text, const style::font &font,
				const QColor &color) {
			auto label = MakeLabel(this, true);
			label->setAttribute(Qt::WA_TransparentForMouseEvents);
			label->setText(text);
			label->setFont(font->f);
			SetLabelColor(label, color);
			layout->addWidget(label);
		};
		addLine(_host, st::webPageTitleFont, _accent);
		if (!title.isEmpty()) {
			addLine(title.left(200), st::webPageTitleFont, colors.historyTextFg->c);
		}
		if (!description.isEmpty()) {
			addLine(description.left(360), st::msgFont, colors.historyTextFg->c);
		}
	}

	QString accessibilityName() override {
		return _host;
	}

protected:
	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		PaintPreviewBackground(p, rect(), _accent);
		paintRipple(p, 0, 0);
	}

private:
	const QColor _accent;
	const QString _host;

};

ReplyTarget MakeReplyTarget(const Message &message, const QString &name) {
	auto text = message.text.simplified();
	if (text.isEmpty() && !message.attachments.empty()) {
		text = message.attachments.front().fileName;
	}
	if (text.isEmpty()) {
		text = message.linkPreview.title;
	}
	return {
		.guid = message.guid,
		.name = message.outgoing ? tr::lng_from_you(tr::now) : name,
		.text = text.isEmpty()
			? tr::lng_bluebubbles_unsupported_message(tr::now)
			: std::move(text),
	};
}

std::vector<Message> VisibleHistory(
		const std::vector<Message> &messages,
		const std::vector<PendingActionView> &pending) {
	auto projected = std::optional<std::vector<Message>>();
	auto order = qint64();
	for (const auto &action : pending) {
		if (action.reaction) {
			if (!projected) {
				projected.emplace(messages);
			}
			projected->push_back({
				.guid = u"pending-reaction:"_q + action.requestId,
				.date = std::numeric_limits<qint64>::max(),
				.outgoing = true,
				.tapback = TapbackEvent{
					.parentGuid = action.targetGuid,
					.actor = u"self"_q,
					.rowId = ++order,
					.kind = *action.reaction,
				},
			});
		}
	}
	return ApplyTapbacks(projected ? *projected : messages);
}

struct PendingMessageRow {
	Message message;
	Error error = Error::None;

	friend bool operator==(
		const PendingMessageRow &,
		const PendingMessageRow &) = default;
};

std::vector<PendingMessageRow> PendingMessages(
		const std::vector<Message> &messages,
		const std::vector<PendingActionView> &pending) {
	auto result = std::vector<PendingMessageRow>();
	for (const auto &action : pending) {
		if (action.reply && std::ranges::none_of(messages, [&](const Message &row) {
				return row.guid.compare(action.reply->guid, Qt::CaseInsensitive) == 0;
			})) {
			result.push_back({ *action.reply, action.error });
		}
	}
	return result;
}

class MessageQuote final : public QWidget {
public:
	MessageQuote(
		QWidget *parent,
		const ReplyTarget &target,
		const Ui::MessageStyle &colors)
	: QWidget(parent)
	, _name(target.name)
	, _text(target.text)
	, _accent(colors.msgReplyBarColor->c)
	, _textColor(colors.historyTextFg->c) {
		setAccessibleName(_name);
		setAccessibleDescription(_text);
		setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
	}

	QSize sizeHint() const override {
		const auto margins = st::blueBubblesLinkMargins;
		const auto desired = std::max(
			st::webPageTitleFont->width(_name),
			st::msgFont->width(_text));
		return {
			std::min(desired, st::blueBubblesMediaSize.width())
				+ margins.left() + margins.right(),
			st::webPageTitleFont->height
				+ (_text.isEmpty() ? 0 : st::msgFont->height)
				+ margins.top() + margins.bottom(),
		};
	}

protected:
	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		PaintPreviewBackground(p, rect(), _accent);
		const auto area = rect().marginsRemoved(st::blueBubblesLinkMargins);
		const auto line = [&](const QString &text, const style::font &font,
				const QColor &color, int y) {
			p.setPen(color);
			p.setFont(font->f);
			p.drawText(
				style::rtlrect(QRect(area.x(), y, area.width(), font->height), width()),
				Qt::AlignLeading | Qt::AlignVCenter,
				p.fontMetrics().elidedText(text, Qt::ElideRight, area.width()));
		};
		line(_name, st::webPageTitleFont, _accent, area.y());
		if (!_text.isEmpty()) {
			line(_text, st::msgFont, _textColor,
				area.y() + st::webPageTitleFont->height);
		}
	}

private:
	const QString _name;
	const QString _text;
	const QColor _accent;
	const QColor _textColor;

};

QPushButton *AddButton(
		QBoxLayout *layout,
		rpl::producer<QString> text,
		Fn<void()> callback,
		rpl::lifetime &lifetime) {
	const auto button = new QPushButton(layout->parentWidget());
	button->setAutoDefault(false);
	layout->addWidget(button);
	std::move(text) | rpl::on_next([=](const QString &value) {
		button->setText(value);
	}, lifetime);
	QObject::connect(button, &QPushButton::clicked, button, std::move(callback));
	return button;
}

class HistoryScroll final : public Ui::ScrollArea {
public:
	HistoryScroll(QWidget *parent, not_null<Ui::ChatTheme*> theme)
	: ScrollArea(parent, st::historyScroll)
	, _theme(theme) {
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
		setWidgetResizable(true);
		_theme->repaintBackgroundRequests() | rpl::on_next([=] {
			viewport()->update();
		}, lifetime());
		const auto bar = verticalScrollBar();
		connect(bar, &QScrollBar::valueChanged, this, [=](int value) {
			_followLatest = (value == bar->maximum());
		});
		connect(bar, &QScrollBar::rangeChanged, this, [=](int, int maximum) {
			if (_followLatest) {
				bar->setValue(maximum);
			}
		});
	}
	void ensureViewport() {
		if (!contentsRect().isEmpty() && viewport()->size().isEmpty()) {
			// Relayout Qt's viewport if it kept its initial zero size.
			setViewportMargins(viewportMargins());
		}
	}
	[[nodiscard]] bool followingLatest() const {
		return _followLatest;
	}
	void scrollToLatest() {
		_followLatest = true;
		const auto bar = verticalScrollBar();
		bar->setValue(bar->maximum());
	}

protected:
	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(viewport());
		Window::SectionWidget::PaintBackground(
			p,
			_theme,
			viewport()->size(),
			e->rect());
	}

private:
	const not_null<Ui::ChatTheme*> _theme;
	bool _followLatest = true;

};

class DayLabel final : public QLabel {
public:
	DayLabel(
			QWidget *parent,
			not_null<const Ui::ChatStyle*> style,
			const QDate &day)
	: QLabel(QLocale().toString(day, QLocale::LongFormat), parent)
	, _style(style) {
		setTextFormat(Qt::PlainText);
		setFont(st::msgServiceFont->f);
		setContentsMargins(st::msgServicePadding);
		SetLabelColor(this, _style->msgServiceFg()->c);
	}

protected:
	void paintEvent(QPaintEvent *e) override {
		{
			auto p = QPainter(this);
			p.setRenderHint(QPainter::Antialiasing);
			p.setPen(Qt::NoPen);
			p.setBrush(_style->imageStyle(false).msgServiceBg->c);
			p.drawRoundedRect(
				rect(),
				st::blueBubblesDayRadius,
				st::blueBubblesDayRadius);
		}
		QLabel::paintEvent(e);
	}

private:
	const not_null<const Ui::ChatStyle*> _style;

};

class MessageBody final : public Ui::FlatLabel {
public:
	MessageBody(QWidget *parent, const style::FlatLabel &style);

	void setDateSkip(QSize skip);
	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;
	int heightForWidth(int width) const override;

protected:
	void resizeEvent(QResizeEvent *e) override;

private:
	int _dateSkipWidth = 0;

};

MessageBody::MessageBody(QWidget *parent, const style::FlatLabel &style)
: Ui::FlatLabel(parent, style) {
	auto policy = QSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
	policy.setHeightForWidth(true);
	setSizePolicy(policy);
}

void MessageBody::setDateSkip(QSize skip) {
	_dateSkipWidth = skip.width();
	setSkipBlock(skip.width(), skip.height());
}

QSize MessageBody::sizeHint() const {
	const auto width = std::min(textMaxWidth(), st::msgMaxWidth);
	return { width, heightForWidth(width) };
}

QSize MessageBody::minimumSizeHint() const {
	return { _dateSkipWidth, st::messageTextStyle.font->height };
}

int MessageBody::heightForWidth(int width) const {
	const auto self = const_cast<MessageBody*>(this);
	const auto required = self->resizeGetHeight(width);
	if (width != this->width()) {
		self->resizeGetHeight(this->width());
	}
	return required;
}

void MessageBody::resizeEvent(QResizeEvent *e) {
	resizeGetHeight(width());
	Ui::FlatLabel::resizeEvent(e);
}

class ReactionBadges final : public QWidget {
public:
	ReactionBadges(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		bool outgoing,
		const std::vector<TapbackCount> &reactions);

	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;
	int heightForWidth(int width) const override;

protected:
	void paintEvent(QPaintEvent *e) override;

private:
	struct Badge {
		QString emoji;
		QString count;
		int width = 0;
		bool own = false;
	};

	int layoutBadges(
		int width,
		const Fn<void(const Badge &, const QRect &)> &paint = nullptr) const;

	const not_null<const Ui::ChatStyle*> _style;
	const bool _outgoing;
	std::vector<Badge> _badges;
	int _minimumWidth = 0;
	int _naturalWidth = 0;

};

ReactionBadges::ReactionBadges(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		bool outgoing,
		const std::vector<TapbackCount> &reactions)
: QWidget(parent)
, _style(style)
, _outgoing(outgoing) {
	auto policy = QSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
	policy.setHeightForWidth(true);
	setSizePolicy(policy);
	setAttribute(Qt::WA_TransparentForMouseEvents);

	const auto padding = st::reactionInlinePadding;
	const auto locale = QLocale();
	auto description = QStringList();
	_badges.reserve(reactions.size());
	for (const auto &reaction : reactions) {
		auto emoji = TapbackEmoji(reaction);
		const auto total = locale.toString(reaction.count);
		auto count = reaction.count > 1 ? total : QString();
		const auto width = padding.left()
			+ st::reactionInlineSize
			+ (count.isEmpty()
				? 0
				: st::reactionInlineSkip + st::semiboldFont->width(count))
			+ padding.right();
		_minimumWidth = std::max(_minimumWidth, width);
		_naturalWidth += width
			+ (_badges.empty() ? 0 : st::reactionInlineBetween);
		description.push_back(emoji + u' ' + total);
		_badges.push_back({
			.emoji = std::move(emoji),
			.count = std::move(count),
			.width = width,
			.own = reaction.own,
		});
	}
	setAccessibleName(description.join(u", "_q));
}

QSize ReactionBadges::sizeHint() const {
	const auto width = std::min(_naturalWidth, st::msgMaxWidth);
	return { width, heightForWidth(width) };
}

QSize ReactionBadges::minimumSizeHint() const {
	const auto padding = st::reactionInlinePadding;
	return { _minimumWidth, padding.top() + st::reactionInlineSize + padding.bottom() };
}

int ReactionBadges::heightForWidth(int width) const {
	return layoutBadges(width);
}

int ReactionBadges::layoutBadges(
		int width,
		const Fn<void(const Badge &, const QRect &)> &paint) const {
	const auto between = st::reactionInlineBetween;
	const auto height = minimumSizeHint().height();
	auto x = 0;
	auto y = 0;
	for (const auto &badge : _badges) {
		if (x > 0 && x + badge.width > width) {
			x = 0;
			y += height + between;
		}
		if (paint) {
			paint(badge, QRect(width - x - badge.width, y, badge.width, height));
		}
		x += badge.width + between;
	}
	return y + height;
}

void ReactionBadges::paintEvent(QPaintEvent *e) {
	const auto &colors = _style->messageStyle(_outgoing, false);
	const auto size = st::reactionInlineSize;
	const auto countFont = st::semiboldFont;
	const auto emojiSize = Ui::Emoji::GetSizeNormal();
	const auto logicalSize = emojiSize / float64(style::DevicePixelRatio());
	auto p = QPainter(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setFont(countFont->f);
	layoutBadges(width(), [&](const Badge &badge, const QRect &outer) {
		const auto background = style::rtlrect(outer, width());
		if (!e->rect().intersects(background)) {
			return;
		}
		p.setPen(Qt::NoPen);
		_style->paintReactionBackground(p, background, badge.own
			? colors.msgFileBg->c
			: Ui::BlendColors(
				colors.msgBg->c,
				colors.msgFileBg->c,
				_outgoing ? 0.18 : 0.12));
		p.setPen((!badge.own
			? colors.msgServiceFg
			: _outgoing
			? _style->historyFileOutIconFg()
			: _style->historyFileInIconFg())->c);

		const auto inner = outer.marginsRemoved(st::reactionInlinePadding);
		const auto icon = style::rtlrect(
			QRect(inner.topLeft(), QSize(size, size)),
			width());
		if (const auto emoji = Ui::Emoji::Find(badge.emoji)) {
			p.save();
			p.translate(icon.topLeft());
			p.scale(size / logicalSize, size / logicalSize);
			Ui::Emoji::Draw(p, emoji, emojiSize, 0, 0);
			p.restore();
		} else {
			p.drawText(icon, Qt::AlignCenter, badge.emoji);
		}
		if (!badge.count.isEmpty()) {
			const auto count = style::rtlrect(
				inner.adjusted(size + st::reactionInlineSkip, 0, 0, 0),
				width());
			p.drawText(count, Qt::AlignCenter, badge.count);
		}
	});
}

class MessageDate final : public Ui::RpWidget {
public:
	MessageDate(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		Ui::Text::String time,
		QPoint inset,
		bool outgoing,
		bool overMedia);
	QAccessible::Role accessibilityRole() override;
	QString accessibilityName() override;

protected:
	bool eventFilter(QObject *watched, QEvent *e) override;
	void paintEvent(QPaintEvent *e) override;

private:
	void place();

	const not_null<const Ui::ChatStyle*> _style;
	const Ui::Text::String _time;
	const QPoint _inset;
	const bool _outgoing;
	const bool _overMedia;

};

MessageDate::MessageDate(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		Ui::Text::String time,
		QPoint inset,
		bool outgoing,
		bool overMedia)
: Ui::RpWidget(parent)
, _style(style)
, _time(std::move(time))
, _inset(inset)
, _outgoing(outgoing)
, _overMedia(overMedia) {
	const auto padding = _overMedia ? st::msgDateImgPadding : QPoint();
	setFixedSize(
		_time.maxWidth() + 2 * padding.x(),
		_time.minHeight() + 2 * padding.y());
	setAttribute(Qt::WA_TransparentForMouseEvents);
	parent->installEventFilter(this);
	place();
}

QAccessible::Role MessageDate::accessibilityRole() {
	return QAccessible::Role::StaticText;
}

QString MessageDate::accessibilityName() {
	return _time.toString();
}

bool MessageDate::eventFilter(QObject *watched, QEvent *e) {
	if (watched == parentWidget() && e->type() == QEvent::Resize) {
		place();
	}
	return Ui::RpWidget::eventFilter(watched, e);
}

void MessageDate::place() {
	const auto available = parentWidget()->size() - size();
	const auto area = QRect(
		QPoint(available.width(), available.height()) - _inset,
		size());
	move(style::rtlrect(area, parentWidget()->width()).topLeft());
}

void MessageDate::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	if (_overMedia) {
		const auto &colors = _style->imageStyle(false);
		Ui::FillRoundRect(p, rect(), colors.msgDateImgBg, colors.msgDateImgBgCorners);
	}
	p.setPen((_overMedia
		? _style->msgDateImgFg()
		: _style->messageStyle(_outgoing, false).msgDateFg)->c);
	_time.draw(p, {
		.position = _overMedia ? st::msgDateImgPadding : QPoint(),
		.availableWidth = _time.maxWidth(),
		.clip = e->rect(),
	});
}

class MessageBubbleLayout final : public QVBoxLayout {
public:
	explicit MessageBubbleLayout(QWidget *parent) : QVBoxLayout(parent) {
	}

	int heightForWidth(int width) const override {
		return QVBoxLayout::heightForWidth(alignedWidth(width));
	}

	int minimumHeightForWidth(int width) const override {
		return QVBoxLayout::minimumHeightForWidth(alignedWidth(width));
	}

private:
	int alignedWidth(int width) const {
		return std::min({ width, sizeHint().width(), parentWidget()->maximumWidth() });
	}

};

class MessageBubble final : public QWidget {
public:
	MessageBubble(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		const Message &message,
		const ContactCard &contact,
		const std::optional<ReplyTarget> &quote,
		Error sendError,
		bool showSender,
		bool tail,
		Fn<void(AttachmentTile*)> addAttachment,
		Fn<void(not_null<Ui::PopupMenu*>)> fillMenu);
	bool setReactions(const std::vector<TapbackCount> &reactions);

protected:
	void paintEvent(QPaintEvent *e) override;
	void contextMenuEvent(QContextMenuEvent *e) override;

private:
	const not_null<const Ui::ChatStyle*> _style;
	const bool _outgoing;
	const bool _tail;
	const Fn<void(not_null<Ui::PopupMenu*>)> _fillMenu;
	QVBoxLayout *_outer = nullptr;
	QVBoxLayout *_content = nullptr;
	ReactionBadges *_badges = nullptr;
	std::vector<TapbackCount> _reactions;
	QMargins _bubbleMargins;
	style::FlatLabel _bodyStyle;
	std::unique_ptr<MessageBody> _body;
	base::unique_qptr<Ui::PopupMenu> _menu;

};

MessageBubble::MessageBubble(
		QWidget *parent,
		not_null<const Ui::ChatStyle*> style,
		const Message &message,
		const ContactCard &contact,
		const std::optional<ReplyTarget> &quote,
		Error sendError,
		bool showSender,
		bool tail,
		Fn<void(AttachmentTile*)> addAttachment,
		Fn<void(not_null<Ui::PopupMenu*>)> fillMenu)
: QWidget(parent)
, _style(style)
, _outgoing(message.outgoing)
, _tail(tail)
, _fillMenu(std::move(fillMenu))
, _bodyStyle(st::blueBubblesMessageBody) {
	const auto &colors = _style->messageStyle(_outgoing, false);
	_bodyStyle.textFg = colors.historyTextFg;
	_bodyStyle.palette = colors.textPalette;
	const auto left = (_tail && !_outgoing) ? colors.tailLeft.width() : 0;
	const auto right = (_tail && _outgoing) ? colors.tailRight.width() : 0;
	_bubbleMargins = QMargins(left, 0, right, st::blueBubblesBubbleShadow);
	setMaximumWidth(st::msgMaxWidth);

	_outer = new MessageBubbleLayout(this);
	_outer->setContentsMargins(QMargins());
	_outer->setSpacing(0);
	const auto layout = _content = new QVBoxLayout();
	layout->setContentsMargins(st::msgPadding + _bubbleMargins);
	layout->setSpacing(st::blueBubblesBubbleSpacing);
	_outer->addLayout(layout);
	setReactions(message.reactions);
	const auto author = contact.name.isEmpty() ? message.sender : contact.name;
	if (showSender && !author.isEmpty()) {
		auto row = new QHBoxLayout();
		row->setSpacing(st::blueBubblesSpacing);
		if (!contact.avatar.isNull()) {
			const auto avatar = new QLabel(this);
			avatar->setPixmap(AvatarPixmap(
				contact.avatar,
				st::blueBubblesAuthorAvatarSize));
			row->addWidget(avatar, 0, Qt::AlignVCenter);
		}
		const auto sender = MakeLabel(this, true);
		sender->setText(author);
		sender->setFont(st::msgNameFont->f);
		SetLabelColor(sender, colors.msgServiceFg->c);
		row->addWidget(sender, 1);
		layout->addLayout(row);
	}
	if (quote) {
		layout->addWidget(new MessageQuote(this, *quote, colors));
	}
	if (sendError != Error::None) {
		const auto status = MakeLabel(this, true);
		const auto unconfirmed = (sendError == Error::SendUnconfirmed)
			|| (sendError == Error::MacActionUnconfirmed);
		status->setText(unconfirmed
			? u"Delivery not confirmed"_q
			: message.replyToGuid.isEmpty()
			? u"Message could not be sent"_q
			: u"Reply could not be sent"_q);
		status->setFont(st::blueBubblesStatusFont->f);
		SetLabelColor(status, colors.msgServiceFg->c);
		layout->addWidget(status);
	}

	auto lastTile = static_cast<AttachmentTile*>(nullptr);
	for (const auto &attachment : message.attachments) {
		const auto tile = new AttachmentTile(this, _style, attachment, _outgoing);
		layout->addWidget(tile);
		addAttachment(tile);
		lastTile = tile;
	}

	const auto &preview = message.linkPreview;
	auto firstLink = QUrl();
	if (!message.text.isEmpty()
		|| (message.attachments.empty() && preview.url.isEmpty())) {
		_body = std::make_unique<MessageBody>(this, _bodyStyle);
		firstLink = SetupMessageText(not_null(_body.get()), message.text.isEmpty()
			? tr::lng_bluebubbles_unsupported_message(tr::now)
			: message.text);
		_body->setContextMenuHook([this](Ui::FlatLabel::ContextMenuRequest request) {
			_body->fillContextMenu(request);
			_fillMenu(request.menu);
		});
		layout->addWidget(_body.get());
	}
	const auto previewUrl = preview.url.isEmpty()
		? QUrl()
		: WebUrl(preview.url.toString(QUrl::FullyEncoded));
	if (!previewUrl.isEmpty()) {
		const auto card = new LinkCard(
			this,
			previewUrl,
			preview.title,
			preview.description,
			colors);
		layout->addWidget(card);
		if (!preview.image.guid.isEmpty()) {
			auto image = preview.image;
			if (image.mimeType.isEmpty()) {
				image.mimeType = u"image/unknown"_q;
			}
			const auto tile = new AttachmentTile(
				card,
				_style,
				std::move(image),
				_outgoing);
			card->layout()->addWidget(tile);
			addAttachment(tile);
			tile->setClickedCallback([=] {
				File::OpenUrl(previewUrl.toString(QUrl::FullyEncoded));
			});
		}
	} else if (!firstLink.isEmpty()) {
		layout->addWidget(new LinkCard(this, firstLink, {}, {}, colors));
	}

	auto time = Ui::Text::String(
		st::msgDateTextStyle,
		QLocale().toString(
			QDateTime::fromMSecsSinceEpoch(message.date).time(),
			QLocale::ShortFormat),
		Ui::NameTextOptions());
	const auto dateSkip = QSize(
		st::msgDateSpace + time.maxWidth() - st::msgDateDelta.x(),
		time.minHeight() - st::msgDateDelta.y());
	const auto mediaDate = message.text.isEmpty()
		&& previewUrl.isEmpty()
		&& lastTile
		&& TypeOf(lastTile->attachment()) != AttachmentType::File;
	if (_body && previewUrl.isEmpty() && firstLink.isEmpty()) {
		_body->setDateSkip(dateSkip);
	} else if (!mediaDate) {
		layout->addItem(new QSpacerItem(
			dateSkip.width(),
			dateSkip.height(),
			QSizePolicy::Minimum,
			QSizePolicy::Fixed));
	}
	const auto inset = st::msgPadding + _bubbleMargins;
	new MessageDate(
		mediaDate ? static_cast<QWidget*>(lastTile) : this,
		_style,
		std::move(time),
		mediaDate
			? QPoint(st::msgDateImgDelta, st::msgDateImgDelta)
			: QPoint(inset.right(), inset.bottom()) - st::msgDateDelta,
		_outgoing,
		mediaDate);
}

bool MessageBubble::setReactions(const std::vector<TapbackCount> &reactions) {
	if (_reactions == reactions) {
		return false;
	}
	_reactions = reactions;
	delete base::take(_badges);
	if (reactions.empty()) {
		_bubbleMargins.setTop(0);
		_outer->setContentsMargins(QMargins());
		_content->setContentsMargins(st::msgPadding + _bubbleMargins);
	} else {
		_badges = new ReactionBadges(this, _style, _outgoing, reactions);
		_bubbleMargins.setTop(_badges->minimumSizeHint().height() / 2);
		const auto inset = st::reactionInlineBetween;
		_outer->setContentsMargins(
			_bubbleMargins.left() + inset,
			0,
			_bubbleMargins.right() + inset,
			_bubbleMargins.bottom());
		_content->setContentsMargins(st::msgPadding - QMargins(inset, 0, inset, 0));
		_outer->insertWidget(0, _badges, 0, Qt::AlignTrailing);
		_badges->show();
	}
	updateGeometry();
	update();
	return true;
}

void MessageBubble::paintEvent(QPaintEvent *e) {
	using Corner = Ui::BubbleCornerRounding;
	auto p = QPainter(this);
	Ui::PaintBubble(p, Ui::SimpleBubble{
		.st = _style,
		.geometry = rect().marginsRemoved(_bubbleMargins),
		.outerWidth = width(),
		.outbg = _outgoing,
		.rounding = {
			.topLeft = Corner::Large,
			.topRight = Corner::Large,
			.bottomLeft = (_tail && !_outgoing) ? Corner::Tail : Corner::Large,
			.bottomRight = (_tail && _outgoing) ? Corner::Tail : Corner::Large,
		},
	});
}

void MessageBubble::contextMenuEvent(QContextMenuEvent *e) {
	_menu = base::make_unique_q<Ui::PopupMenu>(this);
	_fillMenu(_menu.get());
	if (_menu->empty()) {
		_menu = nullptr;
		e->ignore();
	} else {
		_menu->popup(e->globalPos());
		e->accept();
	}
}

class Section;

class Memento final : public Window::SectionMemento {
public:
	Memento(QString guid, QString title);

	object_ptr<Window::SectionWidget> createWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		Window::Column column,
		const QRect &geometry) override;

	const QString guid;
	const QString title;
	const QString serverUrl;

};

class Section final : public Window::SectionWidget {
public:
	Section(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		const Memento &memento,
		bool split);

private:
	enum class HistoryChange {
		None,
		Reactions,
		Messages,
	};

	bool showInternal(
		not_null<Window::SectionMemento*> memento,
		const Window::SectionShow &params) override;
	bool sameTypeAs(not_null<Window::SectionMemento*> memento) override;
	QString activeIMessageChat() const override;
	std::shared_ptr<Window::SectionMemento> createMemento() override;
	bool floatPlayerHandleWheelEvent(QEvent *e) override;
	QRect floatPlayerAvailableRect() override;
	void showFinishedHook() override;
	void showEvent(QShowEvent *e) override;
	void hideEvent(QHideEvent *e) override;
	void doSetInnerFocus() override;
	void resizeEvent(QResizeEvent *e) override;

	void setupForm();
	void setupConversation(QVBoxLayout *layout);
	void setupReplyPreview(QVBoxLayout *layout);
	void toggleEmojiPanel();
	void fillMessageMenu(
		not_null<Ui::PopupMenu*> menu,
		const QString &chat,
		const ReplyTarget &target);
	void clearReply();
	[[nodiscard]] bool canStartMacAction() const;
	void updatePalette();
	void updateLayout();
	void updateChatIdentity();
	void updateStatus();
	void updateDraft();
	void updateSendButton();
	void connectServer();
	void updateConnectionStatus();
	void resumeHistory();
	void refresh(bool manual = false);
	void loadHistory(qint64 before = 0, bool manual = false);
	void openChat(const QString &guid, const QString &title);
	void cancelReads();
	[[nodiscard]] QObject *mediaContext();
	void registerAttachment(AttachmentTile *tile);
	void scheduleThumbnailLoad();
	void loadVisibleThumbnails();
	void openAttachment(const Attachment &attachment);
	void saveAttachment(
		QString title,
		std::shared_ptr<QTemporaryFile> file);
	void attach();
	MessageBubble *createMessageBubble(
		QWidget *parent,
		const Message &message,
		const Message *repliedTo,
		bool firstInGroup,
		bool tail,
		std::optional<Error> pending = std::nullopt);
	void renderHistory(bool keepOlderPosition = false);
	void renderPendingMessages(std::vector<PendingMessageRow> messages);
	void updatePendingMessages(const std::vector<PendingActionView> &pending);
	void updatePendingHistory(bool changedReactions = false);
	[[nodiscard]] HistoryChange mergeMessages(std::vector<Message> messages);
	[[nodiscard]] bool usable() const;
	void send();

	struct HistoryAnchor {
		int top;
		int maximum;
		bool latest;
		bool keepOlderPosition;
	};

	Workspace &_workspace;
	Client &_client;
	Ui::ChatStyle _chatStyle;
	QWidget *_root = nullptr;
	QLabel *_title = nullptr;
	QLabel *_chatAvatar = nullptr;
	QPushButton *_refresh = nullptr;
	QWidget *_form = nullptr;
	Ui::InputField *_url = nullptr;
	Ui::PasswordInput *_password = nullptr;
	Ui::InputField *_macHost = nullptr;
	QPushButton *_connect = nullptr;
	QLabel *_setupStatus = nullptr;
	QLabel *_httpHint = nullptr;
	QLabel *_historyStatus = nullptr;
	QPushButton *_acknowledgeMacAction = nullptr;
	Ui::RpWidget *_composerBar = nullptr;
	QWidget *_replyPreview = nullptr;
	QLabel *_replyName = nullptr;
	QLabel *_replyText = nullptr;
	Ui::IconButton *_cancelReply = nullptr;
	QPushButton *_older = nullptr;
	Ui::IconButton *_attach = nullptr;
	Ui::SendButton *_send = nullptr;
	HistoryScroll *_history = nullptr;
	QVBoxLayout *_messageLayout = nullptr;
	QWidget *_pendingMessageRows = nullptr;
	QVBoxLayout *_pendingMessageLayout = nullptr;
	Ui::InputField *_composer = nullptr;
	ChatHelpers::TabbedPanel *_emojiPanel = nullptr;
	base::Timer _poll;
	std::unique_ptr<QObject> _historyRequest;
	std::unique_ptr<QObject> _mediaRequests;
	std::optional<HistoryAnchor> _historyAnchor;
	std::vector<Message> _messages;
	std::vector<PendingMessageRow> _displayedPendingMessages;
	QHash<QString, MessageBubble*> _messageBubbles;
	std::vector<AttachmentTile*> _attachmentTiles;
	QCache<QString, QImage> &_thumbnails = SharedThumbnails();
	crl::time _openedAt = 0;
	QSet<QString> _thumbnailRequests;
	QSet<QString> _thumbnailFailures;
	QSet<QString> _openingAttachments;
	QString _selected;
	QString _selectedTitle;
	QString _serverUrl;
	QDate _lastHistoryDay;
	int _selectionVersion = 0;
	int _renderVersion = 0;
	qint64 _latestLoadedDate = 0;
	Error _historyError = Error::None;
	const bool _editingSettings;
	bool _connecting = false;
	bool _historyLoaded = false;
	bool _hasVisibleMessages = false;
	bool _hasEarlier = false;
	bool _hasPendingReactions = false;
	bool _refreshAfterHistory = false;
	bool _restoringDraft = false;
	bool _group = false;
	bool _thumbnailLoadScheduled = false;

};

Memento::Memento(QString guid, QString title)
: guid(std::move(guid))
, title(std::move(title))
, serverUrl(Core::App().blueBubbles().serverUrl()) {
}

object_ptr<Window::SectionWidget> Memento::createWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		Window::Column column,
		const QRect &geometry) {
	auto result = object_ptr<Section>(
		parent, controller, *this, column == Window::Column::Third);
	result->setGeometry(geometry);
	return result;
}

Section::Section(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		const Memento &memento,
		bool split)
: Window::SectionWidget(parent, controller)
, _workspace(GetWorkspace(Core::App().blueBubbles()))
, _client(_workspace.client())
, _chatStyle(rpl::producer<Ui::ColorIndicesCompressed>())
, _poll([=] { resumeHistory(); })
, _editingSettings(memento.guid.isEmpty() || !_client.configured()) {
	_root = new QWidget(this);
	_root->setAutoFillBackground(true);
	auto body = new QVBoxLayout(_root);
	body->setContentsMargins(QMargins());
	body->setSpacing(0);

	const auto topBar = new QWidget(_root);
	topBar->setFixedHeight(st::topBarHeight);
	body->addWidget(topBar);
	auto header = new QHBoxLayout(topBar);
	header->setContentsMargins(QMargins());
	header->setSpacing(st::blueBubblesSpacing);
	const auto &button = split ? st::topBarCloseChoose : st::historyTopBarBack;
	const auto back = new Ui::IconButton(topBar, button);
	back->setFixedSize(button.width, button.height);
	back->setClickedCallback([=] {
		if (split) {
			controller->widget()->sessionContent()->closeSplitChat();
		} else {
			controller->showBackFromStack();
		}
	});
	header->addWidget(back);
	(split ? tr::lng_close() : tr::lng_create_group_back()
	) | rpl::on_next([=](const QString &text) {
		back->setAccessibleName(text);
	}, lifetime());
	_title = MakeLabel(topBar);
	_title->setMinimumWidth(0);
	_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	_title->setFont(st::blueBubblesTitleFont->f);
	header->addWidget(_title, 1);
	_chatAvatar = new QLabel(topBar);
	_chatAvatar->setFixedSize(st::blueBubblesChatAvatarSize,
		st::blueBubblesChatAvatarSize);
	header->addWidget(_chatAvatar);
	tr::lng_bluebubbles_title() | rpl::on_next([=](const QString &text) {
		if (_selectedTitle.isEmpty()) {
			_title->setText(text);
		}
	}, lifetime());
	_refresh = AddButton(header, tr::lng_bluebubbles_refresh(), [=] {
		refresh(true);
	}, lifetime());
	_refresh->setFlat(true);

	setupForm();
	body->addWidget(_form, 1);
	setupConversation(body);

	style::PaletteChanged() | rpl::on_next([=] {
		updatePalette();
		renderHistory();
	}, lifetime());
	Core::App().passcodeLockValue() | rpl::on_next([=](bool locked) {
		_root->setVisible(!locked && !animatingShow());
		if (locked) {
			cancelReads();
		} else {
			resumeHistory();
		}
	}, lifetime());
	_workspace.connectionChanges() | rpl::on_next([=] {
		cancelReads();
		_thumbnails.clear();
		_thumbnailFailures.clear();
		if (_selected.isEmpty()) {
			return;
		} else if (_serverUrl != _client.serverUrl()) {
			if (split) {
				controller->widget()->sessionContent()->closeSplitChat();
				return;
			}
			openChat({}, {});
			controller->setActiveIMessageChat({});
		} else {
			_historyError = Error::None;
			updateDraft();
			refresh();
		}
	}, lifetime());
	_workspace.chatListChanges() | rpl::on_next([=] {
		updateConnectionStatus();
		updateChatIdentity();
	}, lifetime());
	_workspace.contactsChanges() | rpl::on_next([=] {
		if (!_selected.isEmpty()) {
			renderHistory();
		}
	}, lifetime());
	_workspace.draftChanges() | rpl::on_next([=](const QString &chat) {
		if (chat == _selected) {
			updateDraft();
		} else {
			updateStatus();
		}
	}, lifetime());
	_workspace.sent() | rpl::on_next([=](const SendUpdate &update) {
		if (update.chat != _selected) {
			return;
		}
		if (!update.message.guid.isEmpty()) {
			const auto changed = mergeMessages({ update.message });
			const auto reconciled = _workspace.reconcilePendingActions(_selected, _messages);
			if (changed == HistoryChange::Messages) {
				renderHistory();
			} else if (reconciled || changed == HistoryChange::Reactions) {
				updatePendingHistory(true);
			}
		}
		loadHistory();
		updateDraft();
	}, lifetime());
	_workspace.macActionFinished() | rpl::on_next([=](const QString &chat) {
		if (chat == _selected) {
			if (_historyRequest) {
				_refreshAfterHistory = true;
			} else {
				refresh();
			}
		}
		updateStatus();
	}, lifetime());
	_client.localChanges() | rpl::on_next([=] {
		// A local Messages database change may touch the open chat.
		if (_selected.isEmpty() || !isVisible()) {
			return;
		} else if (_historyRequest) {
			_refreshAfterHistory = true;
		} else {
			refresh();
		}
	}, lifetime());
	_workspace.pendingActionsChanges() | rpl::on_next([=](const QString &chat) {
		if (chat == _selected) {
			updateStatus();
			Ui::PostponeCall(this, [=] {
				if (chat == _selected) {
					updatePendingHistory();
				}
			});
		}
	}, lifetime());

	updatePalette();
	if (!_editingSettings && memento.serverUrl == _client.serverUrl()) {
		openChat(memento.guid, memento.title);
	}
	updateLayout();
	updateStatus();
	_poll.callEach(kPollInterval);
}

void Section::setupForm() {
	_form = new QWidget(_root);
	auto form = new QVBoxLayout(_form);
	form->setContentsMargins(st::blueBubblesPadding);
	form->setSpacing(st::blueBubblesSpacing);
	form->setAlignment(Qt::AlignTop);
	_url = new Ui::InputField(
		_form,
		st::defaultInputField,
		tr::lng_bluebubbles_server_url(),
		_client.serverUrl());
	_url->setInputMethodHints(Qt::ImhUrlCharactersOnly
		| Qt::ImhNoAutoUppercase
		| Qt::ImhNoPredictiveText);
	_url->setFixedHeight(st::defaultInputField.heightMin);
	_url->setMaximumWidth(st::blueBubblesFormWidth);
	form->addWidget(_url);

	_password = new Ui::PasswordInput(
		_form,
		st::defaultInputField,
		tr::lng_connection_password_ph());
	_password->setFixedHeight(st::defaultInputField.heightMin);
	_password->setMaximumWidth(st::blueBubblesFormWidth);
	form->addWidget(_password);
	_macHost = new Ui::InputField(
		_form,
		st::defaultInputField,
		rpl::single(u"Mac SSH (optional)"_q),
		_workspace.macHost());
	_macHost->setInputMethodHints(Qt::ImhLatinOnly
		| Qt::ImhNoAutoUppercase
		| Qt::ImhNoPredictiveText);
	_macHost->setFixedHeight(st::defaultInputField.heightMin);
	_macHost->setMaximumWidth(st::blueBubblesFormWidth);
	form->addWidget(_macHost);
	_httpHint = MakeLabel(_form, true);
	_httpHint->setMaximumWidth(st::blueBubblesFormWidth);
	form->addWidget(_httpHint);
	tr::lng_bluebubbles_http_hint() | rpl::on_next([=](const QString &value) {
		_httpHint->setText(value);
	}, lifetime());
	_setupStatus = MakeLabel(_form, true);
	form->addWidget(_setupStatus);
	_setupStatus->hide();
	auto actions = new QHBoxLayout();
	form->addLayout(actions);
	actions->setSpacing(st::blueBubblesSpacing);
	_connect = AddButton(actions, tr::lng_bluebubbles_connect(), [=] {
		connectServer();
	}, lifetime());
	actions->addStretch();
	_url->submits() | rpl::on_next([=] {
		_password->setFocus();
	}, lifetime());
	connect(_password, &QLineEdit::returnPressed, this, [=] {
		connectServer();
	});
	_macHost->submits() | rpl::on_next([=] {
		connectServer();
	}, lifetime());
}

void Section::setupConversation(QVBoxLayout *layout) {
	_historyStatus = MakeLabel(_root, true);
	_historyStatus->setContentsMargins(st::blueBubblesPadding);
	layout->addWidget(_historyStatus);
	_acknowledgeMacAction = AddButton(
		layout,
		rpl::single(u"I checked Messages"_q),
		[=] {
			if (usable() && _workspace.unconfirmedMacChat() == _selected) {
				_workspace.resetMacAction(_selected);
			}
		},
		lifetime());
	layout->setAlignment(_acknowledgeMacAction, Qt::AlignHCenter);
	_history = new HistoryScroll(
		_root,
		controller()->defaultChatTheme().get());
	layout->addWidget(_history, 1);
	_history->scrolls() | rpl::on_next([=] {
		scheduleThumbnailLoad();
	}, lifetime());
	auto content = object_ptr<QWidget>(_history);
	_messageLayout = new QVBoxLayout(content);
	_messageLayout->setSizeConstraint(QLayout::SetMinimumSize);
	_messageLayout->setContentsMargins(st::blueBubblesHistoryMargins);
	_messageLayout->setSpacing(st::blueBubblesMessageSpacing);
	_messageLayout->addStretch(1);
	_older = AddButton(_messageLayout, tr::lng_bluebubbles_older(), [=] {
		if (!_messages.empty()) {
			loadHistory(_messages.front().date);
		}
	}, lifetime());
	_messageLayout->setAlignment(_older, Qt::AlignHCenter);
	_pendingMessageRows = new QWidget(content);
	_pendingMessageLayout = new QVBoxLayout(_pendingMessageRows);
	_pendingMessageLayout->setContentsMargins(QMargins());
	_pendingMessageLayout->setSpacing(st::blueBubblesMessageSpacing);
	_messageLayout->addWidget(_pendingMessageRows);
	_pendingMessageRows->hide();
	_history->setOwnedWidget(std::move(content))->show();

	_composerBar = new Ui::RpWidget(_root);
	_composerBar->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
	_composerBar->setAutoFillBackground(true);
	layout->addWidget(_composerBar);
	const auto composerLayout = new QVBoxLayout(_composerBar);
	composerLayout->setContentsMargins(QMargins());
	composerLayout->setSpacing(0);
	setupReplyPreview(composerLayout);
	auto compose = new QHBoxLayout();
	composerLayout->addLayout(compose);
	const auto &padding = st::defaultComposeControls.padding;
	compose->setContentsMargins(padding.left(), 0, padding.right(), 0);
	compose->setSpacing(0);
	_attach = new Ui::IconButton(_composerBar, st::historyAttach);
	_attach->setFixedSize(st::historyAttach.width, st::historyAttach.height);
	_attach->setClickedCallback([=] { attach(); });
	compose->addWidget(_attach, 0, Qt::AlignBottom);
	tr::lng_attach_file() | rpl::on_next([=](const QString &text) {
		_attach->setAccessibleName(text);
		_attach->setToolTip(text);
	}, lifetime());
	_composer = new Ui::InputField(
		_composerBar,
		st::historyComposeField,
		Ui::InputField::Mode::MultiLine,
		tr::lng_message_ph());
	InitMessageFieldGeometry(_composer);
	_composer->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
	_composer->setSubmitSettings(Core::App().settings().sendSubmitWay());
	_composer->setInstantReplaces(Ui::InstantReplaces::Default());
	_composer->setInstantReplacesEnabled(
		Core::App().settings().replaceEmojiValue(),
		Core::App().settings().systemTextReplaceValue());
	const auto field = new QVBoxLayout();
	field->setContentsMargins(0, padding.top(), 0, padding.bottom());
	field->addWidget(_composer);
	compose->addLayout(field, 1);
	const auto emoji = new Ui::EmojiButton(_composerBar, st::historyAttachEmoji);
	emoji->setFixedSize(emoji->size());
	emoji->setClickedCallback([=] { toggleEmojiPanel(); });
	compose->addWidget(emoji, 0, Qt::AlignBottom);
	tr::lng_photo_editor_insert_emoji() | rpl::on_next([=](const QString &text) {
		emoji->setAccessibleName(text);
		emoji->setToolTip(text);
	}, lifetime());
	Ui::Emoji::SuggestionsController::Init(
		_root,
		_composer,
		&controller()->session(),
		{ .suggestExactLastWord = true });
	_send = new Ui::SendButton(_composerBar, st::historySend);
	_send->setFixedSize(_send->size());
	_send->setClickedCallback([=] { send(); });
	compose->addWidget(_send, 0, Qt::AlignBottom);
	tr::lng_send_button() | rpl::on_next([=](const QString &text) {
		_send->setAccessibleName(text);
	}, lifetime());
	_composer->heightChanges() | rpl::on_next([=] {
		_composer->updateGeometry();
	}, lifetime());
	_composer->submits() | rpl::on_next([=] { send(); }, lifetime());
	_composer->cancelled() | rpl::on_next([=] {
		if (_emojiPanel && _emojiPanel->isVisible()) {
			_emojiPanel->hideFast();
		} else {
			clearReply();
		}
	}, lifetime());
	_composer->changes() | rpl::on_next([=] {
		if (!_restoringDraft && !_selected.isEmpty()) {
			_workspace.setDraftText(_selected, _composer->getLastText());
		}
	}, lifetime());
}

void Section::setupReplyPreview(QVBoxLayout *layout) {
	_replyPreview = new QWidget(_composerBar);
	_replyPreview->setAutoFillBackground(true);
	_replyPreview->setFixedHeight(st::historyReplyHeight);
	const auto row = new QHBoxLayout(_replyPreview);
	row->setContentsMargins(st::historyReplyPadding);
	row->setSpacing(st::blueBubblesSpacing);
	const auto icon = new Ui::RpWidget(_replyPreview);
	icon->setFixedSize(st::historyReplyIcon.width(), st::historyReplyIcon.height());
	icon->paintRequest() | rpl::on_next([=] {
		auto p = QPainter(icon);
		st::historyReplyIcon.paint(p, 0, 0, icon->width());
	}, icon->lifetime());
	row->addWidget(icon);
	const auto text = new QVBoxLayout();
	text->setSpacing(0);
	row->addLayout(text, 1);
	_replyName = MakeLabel(_replyPreview);
	_replyName->setFont(st::msgNameFont->f);
	_replyName->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	text->addWidget(_replyName);
	_replyText = MakeLabel(_replyPreview);
	_replyText->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	text->addWidget(_replyText);
	_cancelReply = new Ui::IconButton(_replyPreview, st::historyReplyCancel);
	_cancelReply->setFixedSize(st::historyReplyCancel.width, st::historyReplyCancel.height);
	_cancelReply->setClickedCallback([=] { clearReply(); });
	tr::lng_reply_remove() | rpl::on_next([=](const QString &value) {
		_cancelReply->setAccessibleName(value);
		_cancelReply->setToolTip(value);
	}, lifetime());
	row->addWidget(_cancelReply);
	layout->addWidget(_replyPreview);
	_replyPreview->hide();
}

void Section::fillMessageMenu(
		not_null<Ui::PopupMenu*> menu,
		const QString &chat,
		const ReplyTarget &target) {
	if (target.guid.isEmpty() || chat != _selected || !canStartMacAction()) {
		return;
	}
	const auto version = _selectionVersion;
	const auto generation = _client.generation();
	const auto stillCurrent = [=] {
		return chat == _selected
			&& version == _selectionVersion
			&& generation == _client.generation()
			&& canStartMacAction();
	};
	if (!menu->empty()) {
		menu->addSeparator();
	}
	menu->addAction(tr::lng_context_reply_msg(tr::now), crl::guard(this, [=] {
		if (stillCurrent()) {
			_workspace.setReplyTarget(chat, target);
			_composer->setFocusFast();
		}
	}), &st::menuIconReply);
	auto reactions = std::make_unique<Ui::PopupMenu>(menu.get(), menu->st());
	const auto actions = std::array{
		std::pair(TapbackKind::Love, u"Love"_q),
		std::pair(TapbackKind::Like, u"Like"_q),
		std::pair(TapbackKind::Dislike, u"Dislike"_q),
		std::pair(TapbackKind::Laugh, u"Laugh"_q),
		std::pair(TapbackKind::Emphasize, u"Emphasize"_q),
		std::pair(TapbackKind::Question, u"Question"_q),
	};
	for (const auto &[kind, label] : actions) {
		auto text = TapbackEmoji({ .kind = kind }) + u" "_q + label;
		reactions->addAction(text, crl::guard(this, [=] {
			if (stillCurrent()) {
				_workspace.react(chat, target.guid, kind);
			}
		}));
	}
	menu->addAction(u"React"_q, std::move(reactions), &st::menuIconReactions);
}

void Section::clearReply() {
	const auto draft = _workspace.draft(_selected);
	if (usable() && draft.reply && !draft.sending) {
		_workspace.setReplyTarget(_selected, std::nullopt);
		_composer->setFocusFast();
	}
}

bool Section::canStartMacAction() const {
	const auto draft = _workspace.draft(_selected);
	return usable()
		&& !_selected.isEmpty()
		&& _workspace.canUseMacActions()
		&& _workspace.unconfirmedMacChat().isEmpty()
		&& !draft.sending
		&& draft.error != Error::SendUnconfirmed;
}

void Section::toggleEmojiPanel() {
	if (!usable() || _selected.isEmpty() || !_composer->isEnabled()) {
		return;
	}
	if (!_emojiPanel) {
		using Selector = ChatHelpers::TabbedSelector;
		_emojiPanel = new ChatHelpers::TabbedPanel(
			_root,
			ChatHelpers::TabbedPanelDescriptor{
				.ownedSelector = object_ptr<Selector>(
					nullptr,
					ChatHelpers::TabbedSelectorDescriptor{
						.show = controller()->uiShow(),
						.st = st::defaultEmojiPan,
						.mode = Selector::Mode::UnicodeEmojiOnly,
						.features = {
							.megagroupSet = false,
							.stickersSettings = false,
							.openStickerSets = false,
						},
					}),
			});
		const auto panel = _emojiPanel;
		panel->setDesiredHeightValues(
			st::emojiPanHeightRatio,
			st::emojiPanMinHeight / 2,
			st::emojiPanMaxHeight);
		_composerBar->geometryValue() | rpl::on_next([=](const QRect &geometry) {
			panel->moveBottomRight(geometry.y(), geometry.width());
		}, panel->lifetime());
		controller()->activeIMessageChatValue() | rpl::on_next([=] {
			panel->hideFast();
		}, panel->lifetime());
		Core::App().passcodeLockChanges() | rpl::on_next([=](bool locked) {
			if (locked) {
				panel->hideFast();
			}
		}, panel->lifetime());
		panel->selector()->emojiChosen(
		) | rpl::on_next([=](ChatHelpers::EmojiChosen data) {
			if (usable() && _composer->isEnabled()) {
				Ui::InsertEmojiAtCursor(_composer->textCursor(), data.emoji);
				panel->hideFast();
				_composer->setFocusFast();
			}
		}, panel->lifetime());
	}
	_emojiPanel->toggleAnimated();
}

bool Section::showInternal(
		not_null<Window::SectionMemento*> memento,
		const Window::SectionShow &params) {
	const auto target = dynamic_cast<Memento*>(memento.get());
	if (!target || !isVisible() || _root->isHidden() || animatingShow()) {
		return false;
	} else if (target->guid.isEmpty()) {
		return _editingSettings;
	} else if (_editingSettings
		|| target->guid != _selected
		|| target->serverUrl != _serverUrl
		|| target->serverUrl != _client.serverUrl()) {
		return false;
	}
	openChat(target->guid, target->title);
	return true;
}

bool Section::sameTypeAs(not_null<Window::SectionMemento*> memento) {
	return dynamic_cast<Memento*>(memento.get()) != nullptr;
}

QString Section::activeIMessageChat() const {
	return _editingSettings ? QString() : _selected;
}

std::shared_ptr<Window::SectionMemento> Section::createMemento() {
	return MakeSection(activeIMessageChat(), _selectedTitle);
}

bool Section::floatPlayerHandleWheelEvent(QEvent *e) {
	return _history->isVisible() && _history->viewportEvent(e);
}

QRect Section::floatPlayerAvailableRect() {
	const auto target = _history->isVisible()
		? static_cast<QWidget*>(_history)
		: static_cast<QWidget*>(this);
	return QRect(target->mapToGlobal(QPoint()), target->size());
}

void Section::showFinishedHook() {
	resumeHistory();
}

void Section::showEvent(QShowEvent *e) {
	Window::SectionWidget::showEvent(e);
	Ui::PostponeCall(this, [=] { resumeHistory(); });
}

void Section::hideEvent(QHideEvent *e) {
	Window::SectionWidget::hideEvent(e);
	if (isHidden()) {
		cancelReads();
	}
}

void Section::resumeHistory() {
	if (!isVisible() || animatingShow()) {
		return;
	}
	updateLayout();
	refresh();
	scheduleThumbnailLoad();
}

void Section::doSetInnerFocus() {
	if (_editingSettings) {
		_url->setFocusFast();
	} else if (!_selected.isEmpty()) {
		_composer->setFocusFast();
	} else {
		setFocus();
	}
}

void Section::resizeEvent(QResizeEvent *e) {
	Window::SectionWidget::resizeEvent(e);
	_root->setGeometry(rect());
}

void Section::updatePalette() {
	_chatStyle.apply(controller()->defaultChatTheme().get());
	auto palette = _root->palette();
	palette.setColor(QPalette::Window, st::windowBg->c);
	palette.setColor(QPalette::WindowText, st::windowFg->c);
	palette.setColor(QPalette::Base, st::windowBg->c);
	palette.setColor(QPalette::Text, st::windowFg->c);
	palette.setColor(QPalette::Button, st::windowBgOver->c);
	palette.setColor(QPalette::ButtonText, st::windowFg->c);
	palette.setColor(QPalette::Highlight, st::windowBgActive->c);
	palette.setColor(QPalette::HighlightedText, st::activeButtonFg->c);
	palette.setColor(
		QPalette::Disabled,
		QPalette::ButtonText,
		st::windowSubTextFg->c);
	_root->setPalette(palette);
	_root->setFont(st::normalFont->f);
	auto composer = palette;
	composer.setColor(QPalette::Window, st::historyComposeAreaBg->c);
	_composerBar->setPalette(composer);
	auto reply = composer;
	reply.setColor(QPalette::Window, st::historyReplyBg->c);
	_replyPreview->setPalette(reply);
	SetLabelColor(_replyName, st::historyReplyNameFg->c);
	for (const auto label : {
			_setupStatus,
			_httpHint,
			_historyStatus }) {
		label->setFont(st::blueBubblesStatusFont->f);
		SetLabelColor(label, st::windowSubTextFg->c);
	}
}

void Section::updateLayout() {
	if (animatingShow()) {
		return;
	}
	SetSectionChildVisible(_root, !Core::App().passcodeLocked());
	SetSectionChildVisible(_form, _editingSettings);
	SetSectionChildVisible(_history, !_editingSettings);
	const auto selected = !_selected.isEmpty();
	_title->setText(_selectedTitle.isEmpty()
		? tr::lng_bluebubbles_title(tr::now)
		: _selectedTitle);
	_refresh->setVisible(!_editingSettings && selected);
	SetSectionChildVisible(_composerBar, !_editingSettings && selected);
	_older->setVisible(selected && _hasEarlier);
	if (!_editingSettings) {
		_root->layout()->activate();
		_history->ensureViewport();
	}
}

void Section::updateChatIdentity() {
	const auto &chats = _workspace.chatList().chats;
	const auto chat = std::ranges::find(chats, _selected, &Chat::guid);
	if (chat == chats.end()) {
		_group = false;
		_chatAvatar->hide();
		return;
	}
	_group = chat->isGroup;
	if (!chat->title.isEmpty()) {
		_selectedTitle = chat->title;
		_title->setText(_selectedTitle);
	}
	_chatAvatar->setVisible(!chat->avatar.isNull());
	if (!chat->avatar.isNull()) {
		_chatAvatar->setPixmap(AvatarPixmap(
			chat->avatar,
			st::blueBubblesChatAvatarSize));
	}
}

void Section::updateStatus() {
	const auto draft = _workspace.draft(_selected);
	const auto unconfirmedChat = _workspace.unconfirmedMacChat();
	auto history = ErrorText(draft.error);
	if (history.isEmpty()) {
		history = ErrorText(_workspace.macActionError(_selected));
	}
	if (history.isEmpty() && draft.reply) {
		if (!_workspace.canUseMacActions()) {
			history = ErrorText(Error::MacHelperUnavailable);
		} else if (!unconfirmedChat.isEmpty() && unconfirmedChat != _selected) {
			history = u"Check the earlier iMessage action in its chat "_q
				+ u"before sending a reply."_q;
		}
	}
	if (history.isEmpty()) {
		history = ErrorText(_historyError);
	}
	if (_selected.isEmpty()) {
		history = tr::lng_bluebubbles_select_chat(tr::now);
	} else if (history.isEmpty() && !_hasVisibleMessages) {
		history = !_historyLoaded
			? tr::lng_contacts_loading(tr::now)
			: tr::lng_bluebubbles_empty_history(tr::now);
	}
	_historyStatus->setText(history);
	_historyStatus->setVisible(!_editingSettings && !history.isEmpty());
	_acknowledgeMacAction->setVisible(!_editingSettings
		&& !_selected.isEmpty()
		&& unconfirmedChat == _selected);
	_older->setVisible(!_selected.isEmpty() && _hasEarlier);
	_older->setEnabled(!_historyRequest);
	updateSendButton();
}

void Section::updateDraft() {
	_restoringDraft = true;
	const auto draft = _workspace.draft(_selected);
	if (_composer->getLastText() != draft.text) {
		_composer->setTextWithTags(
			{ draft.text },
			Ui::InputField::HistoryAction::Clear);
		_composer->setCursorPosition(draft.text.size());
	}
	_composer->setDisabled(draft.sending);
	if (draft.reply) {
		_replyName->setText(draft.reply->name);
		_replyText->setText(draft.reply->text);
	}
	SetSectionChildVisible(_replyPreview, draft.reply.has_value());
	_cancelReply->setEnabled(!draft.sending);
	_restoringDraft = false;
	updateStatus();
}

void Section::updateSendButton() {
	const auto draft = _workspace.draft(_selected);
	const auto enabled = !_selected.isEmpty()
		&& !draft.sending
		&& draft.error != Error::SendUnconfirmed;
	const auto sendEnabled = enabled
		&& !draft.text.trimmed().isEmpty()
		&& (!draft.reply || (_workspace.canUseMacActions()
			&& _workspace.unconfirmedMacChat().isEmpty()));
	_send->setState({
		.type = Ui::SendButton::Type::Send,
		.forbidden = !sendEnabled,
	});
	_send->setEnabled(sendEnabled);
	_attach->setEnabled(enabled && !draft.reply
		&& _workspace.canSendAttachment(_selected));
}

void Section::connectServer() {
	if (_connecting || controller()->window().locked()) {
		return;
	}
	if (!_workspace.configure(
			_url->getLastText(),
			_password->getLastText(),
			true,
			_macHost->getLastText())) {
		_setupStatus->setText(tr::lng_bluebubbles_invalid_config(tr::now));
		_setupStatus->show();
		return;
	}
	_password->clear();
	_connecting = true;
	updateConnectionStatus();
}

void Section::updateConnectionStatus() {
	if (!_editingSettings || !_connecting) {
		return;
	}
	const auto &list = _workspace.chatList();
	_connecting = list.loading;
	_connect->setDisabled(list.loading);
	_url->setDisabled(list.loading);
	_password->setDisabled(list.loading);
	_macHost->setDisabled(list.loading);
	const auto status = list.loading
		? tr::lng_contacts_loading(tr::now)
		: ErrorText(list.error);
	_setupStatus->setText(status);
	_setupStatus->setVisible(!status.isEmpty());
	if (!list.loading && list.error == Error::None) {
		Ui::PostponeCall(this, [=] {
			if (_editingSettings && !_connecting && isVisible()
				&& !controller()->window().locked()) {
				controller()->showBackFromStack();
			}
		});
	}
}

bool Section::usable() const {
	return isVisible()
		&& _history->isVisible()
		&& !window()->isMinimized()
		&& !animatingShow()
		&& !controller()->window().locked()
		&& !_editingSettings
		&& _client.configured();
}

void Section::refresh(bool manual) {
	if (!manual && _historyError == Error::Unauthorized) {
		return;
	}
	if (manual && usable()) {
		_historyRequest.reset();
		_thumbnailFailures.clear();
		_workspace.refreshChats(true);
		scheduleThumbnailLoad();
	}
	loadHistory(0, manual);
}

void Section::loadHistory(qint64 before, bool manual) {
	if (!usable() || _selected.isEmpty() || _historyRequest) {
		return;
	}
	if (!before) {
		_refreshAfterHistory = false;
	}
	const auto draft = _workspace.draft(_selected);
	const auto verifyAttempt = (manual
		&& draft.error == Error::SendUnconfirmed) ? draft.sendAttempt : 0;
	const auto version = _selectionVersion;
	const auto started = crl::now();
	_historyRequest = std::make_unique<QObject>();
	updateStatus();
	_client.history(_selected, before, _historyRequest.get(), [=](
			std::vector<Message> messages,
			Error error) {
		if (version != _selectionVersion) {
			return;
		}
		if (const auto opened = base::take(_openedAt)) {
			LOG(("BlueBubbles: a chat opened with %1 cached messages, "
				"its history read in %2 ms."
				).arg(_messages.size()
				).arg(crl::now() - opened));
		}
		_historyRequest.reset();
		const auto refreshAfter = base::take(_refreshAfterHistory);
		_historyError = error;
		DEBUG_LOG(("BlueBubbles history: result %1, rows %2, elapsed %3ms."
			).arg(int(error)).arg(messages.size()).arg(crl::now() - started));
		if (error == Error::None) {
			_historyLoaded = true;
			const auto pageSize = size_t(kHistoryPageSize) + (before ? 1 : 0);
			const auto full = (messages.size() >= pageSize)
				&& messages.back().date > 0;
			const auto first = !_latestLoadedDate;
			const auto gap = !before
				&& full
				&& !first
				&& messages.back().date > _latestLoadedDate
				&& std::ranges::any_of(messages, [](const Message &message) {
					return !message.tapback;
				});
			if (!before && !messages.empty()) {
				_latestLoadedDate = messages.front().date;
			}
			if (gap) {
				_messages.clear();
			}
			if (gap || first) {
				_hasEarlier = full;
			}
			const auto changes = mergeMessages(std::move(messages));
			const auto reconciled = _workspace.reconcilePendingActions(_selected, _messages);
			if (verifyAttempt) {
				_workspace.confirmHistoryRefresh(_selected, verifyAttempt);
			}
			_workspace.resolveContacts(_messages);
			if (!before && window()->isActiveWindow()) {
				// The newest messages are on screen in a window in use.
				_workspace.markChatSeen(_selected);
			}
			_workspace.storeHistory(_selected, {
				.messages = _messages,
				.latestLoadedDate = _latestLoadedDate,
				.hasEarlier = _hasEarlier,
			});
			if (before) {
				_hasEarlier = full
					&& changes != HistoryChange::None
					&& _messages.front().date < before;
			}
			if (changes == HistoryChange::Messages) {
				renderHistory(before != 0);
			} else if (changes == HistoryChange::Reactions || reconciled) {
				updatePendingHistory(true);
			}
			if (!before && first && full && !_hasVisibleMessages && !_messages.empty()) {
				Ui::PostponeCall(this, [=] {
					if (version == _selectionVersion && !_hasVisibleMessages
						&& !_messages.empty()) {
						loadHistory(_messages.front().date);
					}
				});
			}
		}
		updateStatus();
		if (refreshAfter) {
			refresh();
		}
	});
}

void Section::openChat(const QString &guid, const QString &title) {
	_serverUrl = _client.serverUrl();
	_selectedTitle = guid.isEmpty() ? QString() : (title.isEmpty() ? guid : title);
	_history->setAccessibleName(_selectedTitle);
	if (_selected == guid) {
		updateChatIdentity();
		updateLayout();
		if (_messages.empty()) {
			refresh();
		}
		return;
	}
	cancelReads();
	_selected = guid;
	updateChatIdentity();
	_historyLoaded = false;
	_hasEarlier = false;
	_latestLoadedDate = 0;
	_historyError = Error::None;
	_thumbnailFailures.clear();
	_historyAnchor.reset();
	_history->scrollToLatest();
	_messages.clear();
	_openedAt = crl::now();
	if (const auto cached = _workspace.cachedHistory(guid)) {
		// Show what was there last time; the read below adds what's new.
		_messages = cached->messages;
		_latestLoadedDate = cached->latestLoadedDate;
		_hasEarlier = cached->hasEarlier;
		_historyLoaded = true;
		_workspace.reconcilePendingActions(_selected, _messages);
	}
	renderHistory();
	updateDraft();
	updateLayout();
	loadHistory();
	if (!guid.isEmpty()) {
		doSetInnerFocus();
	}
}

void Section::cancelReads() {
	++_selectionVersion;
	_historyRequest.reset();
	_refreshAfterHistory = false;
	_mediaRequests.reset();
	_thumbnailRequests.clear();
	_openingAttachments.clear();
}

QObject *Section::mediaContext() {
	if (!_mediaRequests) {
		_mediaRequests = std::make_unique<QObject>();
	}
	return _mediaRequests.get();
}

void Section::registerAttachment(AttachmentTile *tile) {
	_attachmentTiles.push_back(tile);
	if (const auto image = _thumbnails.object(tile->attachment().guid)) {
		tile->setImage(*image);
	}
	tile->setClickedCallback([=] { openAttachment(tile->attachment()); });
}

void Section::loadVisibleThumbnails() {
	if (!usable() || _selected.isEmpty()) {
		return;
	}
	const auto viewport = _history->viewport();
	const auto visible = viewport->rect();
	const auto maximum = st::blueBubblesMediaSize * style::DevicePixelRatio();
	for (const auto tile : _attachmentTiles) {
		if (_thumbnailRequests.size() >= kThumbnailRequests) {
			break;
		}
		const auto &attachment = tile->attachment();
		const auto &guid = attachment.guid;
		const auto rect = QRect(tile->mapTo(viewport, QPoint()), tile->size());
		if (guid.isEmpty()
			|| !tile->needsThumbnail()
			|| !visible.intersects(rect)
			|| _thumbnailRequests.contains(guid)
			|| _thumbnailFailures.contains(guid)) {
			continue;
		}
		_thumbnailRequests.insert(guid);
		const auto generation = _client.generation();
		const auto version = _selectionVersion;
		const auto finish = crl::guard(this, [=](QImage image) {
			if (version != _selectionVersion || generation != _client.generation()) {
				return;
			}
			_thumbnailRequests.remove(guid);
			if (image.isNull()) {
				_thumbnailFailures.insert(guid);
			} else {
				_thumbnails.insert(
					guid,
					new QImage(image),
					image.sizeInBytes());
				for (const auto tile : _attachmentTiles) {
					if (tile->attachment().guid == guid) {
						tile->setImage(image);
					}
				}
			}
			scheduleThumbnailLoad();
		});
		_client.downloadAttachment(attachment, mediaContext(), [=](
				std::unique_ptr<QTemporaryFile> file,
				Error error) {
			if (file && error == Error::None) {
				ReadAttachmentImage(std::move(file), maximum, finish);
			} else {
				finish(QImage());
			}
		}, maximum.width());
	}
}

void Section::scheduleThumbnailLoad() {
	if (_thumbnailLoadScheduled) {
		return;
	}
	_thumbnailLoadScheduled = true;
	Ui::PostponeCall(this, [=] {
		_thumbnailLoadScheduled = false;
		loadVisibleThumbnails();
	});
}

void Section::openAttachment(const Attachment &attachment) {
	if (!usable()
		|| attachment.guid.isEmpty()
		|| _openingAttachments.contains(attachment.guid)) {
		return;
	}
	const auto version = _selectionVersion;
	const auto generation = _client.generation();
	const auto guid = attachment.guid;
	const auto title = AttachmentTitle(attachment);
	const auto type = TypeOf(attachment);
	_openingAttachments.insert(guid);
	_client.downloadAttachment(attachment, mediaContext(), [=](
			std::unique_ptr<QTemporaryFile> file,
			Error error) {
		_openingAttachments.remove(guid);
		if (version != _selectionVersion || !usable()) {
			return;
		} else if (!file || error != Error::None) {
			controller()->showToast(tr::lng_bluebubbles_media_error(tr::now));
			return;
		}
		const auto downloaded = std::shared_ptr<QTemporaryFile>(std::move(file));
		if (type == AttachmentType::Video) {
			ShowVideo(controller(), title, downloaded);
		} else if (type == AttachmentType::Image) {
			ReadAttachmentImage(downloaded, kMaximumPhotoSize,
				crl::guard(this, [=](QImage image) {
					if (!usable()
						|| version != _selectionVersion
						|| generation != _client.generation()) {
						return;
					} else if (image.isNull()) {
						saveAttachment(title, downloaded);
					} else {
						ShowPhoto(controller(), title, std::move(image));
					}
				}));
		} else {
			saveAttachment(title, downloaded);
		}
	});
}

void Section::saveAttachment(
		QString title,
		std::shared_ptr<QTemporaryFile> file) {
	FileDialog::GetWritePath(
		this,
		tr::lng_save_file(tr::now),
		FileDialog::AllFilesFilter(),
		title,
		crl::guard(this, [=](QString &&path) {
			if (path.isEmpty() || controller()->window().locked()) {
				return;
			}
			const auto source = file->fileName();
			const auto saved = crl::guard(this, [=](bool success) {
				if (!success) {
					controller()->showToast(
						tr::lng_bluebubbles_media_error(tr::now));
				}
			});
			crl::async([file, source, path = std::move(path), saved]() mutable {
				const auto success = SaveAttachment(source, path);
				crl::on_main([file = std::move(file), saved, success]() mutable {
					file.reset();
					saved(success);
				});
			});
		}));
}

void Section::attach() {
	if (!usable() || _selected.isEmpty() || !_attach->isEnabled()) {
		return;
	}
	const auto version = _selectionVersion;
	const auto generation = _client.generation();
	FileDialog::GetOpenPath(
		this,
		tr::lng_choose_files(tr::now),
		FileDialog::AllFilesFilter(),
		crl::guard(this, [=](FileDialog::OpenResult &&result) {
			if (!usable()
				|| !_attach->isEnabled()
				|| version != _selectionVersion
				|| generation != _client.generation()
				|| result.paths.isEmpty()) {
				return;
			}
			const auto path = result.paths.front();
			const auto title = QFileInfo(path).fileName();
			controller()->show(Ui::MakeConfirmBox({
				.text = tr::lng_bluebubbles_send_attachment(
					tr::now,
					lt_filename,
					title,
					lt_chat,
					_selectedTitle),
				.confirmed = crl::guard(this, [=](Fn<void()> close) {
					// Close first: the send then shows in the chat itself.
					close();
					if (usable()
						&& _attach->isEnabled()
						&& version == _selectionVersion
						&& generation == _client.generation()) {
						_workspace.sendAttachment(_selected, path);
					}
				}),
				.confirmText = tr::lng_send_button(),
			}));
		}));
}

Section::HistoryChange Section::mergeMessages(std::vector<Message> messages) {
	auto indexes = QHash<QString, size_t>();
	indexes.reserve(_messages.size());
	for (auto i = size_t(); i != _messages.size(); ++i) {
		indexes.insert(_messages[i].guid, i);
	}
	auto changed = HistoryChange::None;
	const auto markChanged = [&](bool reaction) {
		changed = std::max(changed, reaction
			? HistoryChange::Reactions
			: HistoryChange::Messages);
	};
	for (auto &message : messages) {
		const auto i = indexes.constFind(message.guid);
		if (i == indexes.cend()) {
			markChanged(message.tapback.has_value());
			indexes.insert(message.guid, _messages.size());
			_messages.push_back(std::move(message));
		} else {
			auto &old = _messages[*i];
			if (old != message) {
				markChanged(old.tapback && message.tapback);
				old = std::move(message);
			}
		}
	}
	if (changed != HistoryChange::None) {
		std::ranges::sort(_messages, [](const Message &a, const Message &b) {
			return std::tie(a.date, a.guid) < std::tie(b.date, b.guid);
		});
	}
	return changed;
}

MessageBubble *Section::createMessageBubble(
		QWidget *parent,
		const Message &message,
		const Message *repliedTo,
		bool firstInGroup,
		bool tail,
		std::optional<Error> pending) {
	const auto chat = _selected;
	const auto contact = message.outgoing
		? ContactCard()
		: _workspace.contact(message.senderAddress);
	const auto author = contact.name.isEmpty() ? message.sender : contact.name;
	const auto showSender = !message.outgoing
		&& firstInGroup
		&& _group;
	const auto target = pending
		? ReplyTarget()
		: MakeReplyTarget(message, author.isEmpty() ? _selectedTitle : author);
	auto quote = std::optional<ReplyTarget>();
	if (repliedTo) {
		const auto contactName = _workspace.contact(repliedTo->senderAddress).name;
		const auto name = contactName.isEmpty() ? repliedTo->sender : contactName;
		quote = MakeReplyTarget(*repliedTo, name.isEmpty() ? _selectedTitle : name);
	} else if (!message.replyToGuid.isEmpty()) {
		quote = ReplyTarget{ .name = tr::lng_context_reply_msg(tr::now) };
	}
	return new MessageBubble(
		parent,
		&_chatStyle,
		message,
		contact,
		quote,
		pending.value_or(Error::None),
		showSender,
		tail,
		[=](AttachmentTile *tile) { registerAttachment(tile); },
		[=](not_null<Ui::PopupMenu*> menu) {
			fillMessageMenu(menu, chat, target);
		});
}

void Section::renderPendingMessages(std::vector<PendingMessageRow> messages) {
	while (const auto item = _pendingMessageLayout->takeAt(0)) {
		delete item->widget();
		delete item;
	}
	_displayedPendingMessages = std::move(messages);
	auto day = _lastHistoryDay;
	for (const auto &[message, error] : _displayedPendingMessages) {
		const auto date = QDateTime::fromMSecsSinceEpoch(message.date).date();
		if (date != day) {
			day = date;
			_pendingMessageLayout->addWidget(
				new DayLabel(_pendingMessageRows, &_chatStyle, day),
				0,
				Qt::AlignHCenter);
		}
		const auto repliedTo = message.replyToGuid.isEmpty()
			? _messages.end()
			: std::ranges::find_if(_messages, [&](const Message &row) {
				return row.guid.compare(message.replyToGuid, Qt::CaseInsensitive) == 0;
			});
		const auto bubble = createMessageBubble(
			_pendingMessageRows,
			message,
			(repliedTo == _messages.end()) ? nullptr : &*repliedTo,
			true,
			true,
			error);
		_pendingMessageLayout->addWidget(bubble, 0, Qt::AlignTrailing);
	}
	const auto hasPending = !_displayedPendingMessages.empty();
	SetSectionChildVisible(_pendingMessageRows, hasPending);
	_hasVisibleMessages = !_messageBubbles.empty() || hasPending;
	_messageLayout->activate();
	_messageLayout->parentWidget()->updateGeometry();
}

void Section::updatePendingMessages(const std::vector<PendingActionView> &pending) {
	auto messages = PendingMessages(_messages, pending);
	if (_displayedPendingMessages != messages) {
		renderPendingMessages(std::move(messages));
		updateStatus();
	}
}

void Section::updatePendingHistory(bool changedReactions) {
	const auto reconciled = _workspace.reconcilePendingActions(_selected, _messages);
	const auto pending = _workspace.pendingActions(_selected);
	updatePendingMessages(pending);
	if (reconciled) {
		updateStatus();
	}
	const auto hasPendingReactions = std::ranges::any_of(pending, [](const auto &action) {
		return action.reaction.has_value();
	});
	const auto hadPendingReactions = std::exchange(_hasPendingReactions, hasPendingReactions);
	if (!changedReactions && !reconciled && !hasPendingReactions && !hadPendingReactions) {
		return;
	}
	const auto messages = VisibleHistory(_messages, pending);
	const auto followLatest = _history->followingLatest();
	const auto top = _history->scrollTop();
	auto anchor = static_cast<MessageBubble*>(nullptr);
	auto anchorY = 0;
	if (!followLatest) {
		for (const auto &message : messages) {
			const auto bubble = _messageBubbles.value(message.guid);
			if (bubble && bubble->geometry().bottom() >= top) {
				anchor = bubble;
				anchorY = bubble->y();
				break;
			}
		}
	}
	auto changed = false;
	for (const auto &message : messages) {
		if (const auto bubble = _messageBubbles.value(message.guid)) {
			changed = bubble->setReactions(message.reactions) || changed;
		}
	}
	if (!changed) {
		return;
	}
	_messageLayout->activate();
	_messageLayout->parentWidget()->updateGeometry();
	if (followLatest) {
		_history->scrollToLatest();
	} else if (anchor) {
		_history->scrollToY(top + (anchor->y() - anchorY));
	}
	scheduleThumbnailLoad();
}

void Section::renderHistory(bool keepOlderPosition) {
	if (!_historyAnchor) {
		_historyAnchor = HistoryAnchor{
			.top = _history->scrollTop(),
			.maximum = _history->scrollTopMax(),
			.latest = _history->followingLatest(),
			.keepOlderPosition = keepOlderPosition,
		};
	} else if (keepOlderPosition) {
		_historyAnchor->keepOlderPosition = true;
	}
	_attachmentTiles.clear();
	_messageBubbles.clear();
	while (_messageLayout->count() > 3) {
		const auto item = _messageLayout->takeAt(2);
		delete item->widget();
		delete item;
	}

	const auto pending = _workspace.pendingActions(_selected);
	_hasPendingReactions = std::ranges::any_of(pending, [](const auto &action) {
		return action.reaction.has_value();
	});
	const auto messages = VisibleHistory(_messages, pending);
	auto messagesByGuid = QHash<QString, const Message*>();
	if (std::ranges::any_of(messages, [](const Message &message) {
			return !message.replyToGuid.isEmpty();
		})) {
		messagesByGuid.reserve(messages.size());
		for (const auto &message : messages) {
			messagesByGuid.insert(message.guid.toUpper(), &message);
		}
	}
	const auto dayFor = [](const Message &message) {
		return QDateTime::fromMSecsSinceEpoch(message.date).date();
	};
	const auto grouped = [&](const Message &a, const Message &b) {
		return a.outgoing == b.outgoing
			&& (a.outgoing
				|| (a.senderAddress.isEmpty()
					? a.sender == b.sender
					: a.senderAddress == b.senderAddress))
			&& dayFor(a) == dayFor(b);
	};
	const auto parent = _messageLayout->parentWidget();
	auto day = QDate();
	for (auto i = size_t(); i != messages.size(); ++i) {
		const auto &message = messages[i];
		const auto date = dayFor(message);
		if (date != day) {
			day = date;
			_messageLayout->insertWidget(
				_messageLayout->count() - 1,
				new DayLabel(parent, &_chatStyle, day),
				0,
				Qt::AlignHCenter);
		}
		const auto firstInGroup = !i || !grouped(messages[i - 1], message);
		const auto tail = ((i + 1 == messages.size())
			|| !grouped(message, messages[i + 1]));
		const auto bubble = createMessageBubble(
			parent,
			message,
			messagesByGuid.value(message.replyToGuid.toUpper()),
			firstInGroup,
			tail);
		_messageBubbles.insert(message.guid, bubble);
		_messageLayout->insertWidget(
			_messageLayout->count() - 1,
			bubble,
			0,
			message.outgoing ? Qt::AlignTrailing : Qt::AlignLeading);
	}
	_lastHistoryDay = day;
	renderPendingMessages(PendingMessages(_messages, pending));
	const auto rows = int(messages.size() + _displayedPendingMessages.size());
	const auto version = ++_renderVersion;
	Ui::PostponeCall(this, [=] {
		if (version == _renderVersion) {
			_history->ensureViewport();
			const auto anchor = *base::take(_historyAnchor);
			if (anchor.latest) {
				_history->scrollToLatest();
			} else {
				const auto added = _history->scrollTopMax() - anchor.maximum;
				_history->scrollToY(anchor.top + (anchor.keepOlderPosition ? added : 0));
			}
			const auto root = _root->size();
			const auto scroll = _history->size();
			const auto viewport = _history->viewport()->size();
			const auto content = _history->widget()->size();
			const auto last = _pendingMessageLayout->count()
				? _pendingMessageLayout->itemAt(_pendingMessageLayout->count() - 1)->widget()
				: (_messageLayout->count() > 3)
				? _messageLayout->itemAt(_messageLayout->count() - 2)->widget()
				: nullptr;
			DEBUG_LOG(("BlueBubbles view: %1 rows, root %2x%3, scroll %4x%5, "
				"viewport %6x%7, content %8x%9, last row visible %10, "
				"root visible %11, scroll visible %12."
				).arg(rows
				).arg(root.width()).arg(root.height()
				).arg(scroll.width()).arg(scroll.height()
				).arg(viewport.width()).arg(viewport.height()
				).arg(content.width()).arg(content.height()
				).arg(last && !last->visibleRegion().isEmpty()
				).arg(_root->isVisible()
				).arg(_history->isVisible()));
			scheduleThumbnailLoad();
		}
	});
}

void Section::send() {
	if (usable() && _send->isEnabled()) {
		const auto text = _composer->getLastText();
		_workspace.send(_selected, text);
		if (_workspace.draft(_selected).text.isEmpty()) {
			_history->scrollToLatest();
			updatePendingMessages(_workspace.pendingActions(_selected));
		}
	}
}

} // namespace

std::shared_ptr<Window::SectionMemento> MakeSection(
		QString guid,
		QString title) {
	return std::make_shared<Memento>(std::move(guid), std::move(title));
}

} // namespace BlueBubbles
