/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "bluebubbles/bluebubbles_media_view.h"

#include "core/application.h"
#include "core/core_settings.h"
#include "lang/lang_keys.h"
#include "mainwindow.h"
#include "media/streaming/media_streaming_document.h"
#include "media/streaming/media_streaming_instance.h"
#include "media/streaming/media_streaming_loader_local.h"
#include "media/streaming/media_streaming_player.h"
#include "ui/layers/generic_box.h"
#include "ui/painter.h"
#include "ui/text/format_values.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/continuous_sliders.h"
#include "window/window_session_controller.h"

#include "styles/style_layers.h"
#include "styles/style_media_view.h"

#include <QtCore/QTemporaryFile>
#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtGui/QWheelEvent>

namespace BlueBubbles {
namespace {

using namespace Media::Streaming;

[[nodiscard]] QSize ViewerSize(not_null<Window::SessionController*> controller) {
	const auto available = controller->widget()->size();
	return QSize(
		std::max(1, available.width() - 2 * st::boxRowPadding.left()),
		std::max(1, available.height() - 3 * st::boxTitleHeight)
	).boundedTo(QSize(st::mediaviewDefaultWidth, st::mediaviewDefaultHeight));
}

class PhotoPreview final : public Ui::RpWidget {
public:
	PhotoPreview(QWidget *parent, QImage image, QSize available)
	: RpWidget(parent)
	, _image(std::move(image))
	, _available(available) {
	}

protected:
	int resizeGetHeight(int newWidth) override {
		return _image.size().scaled(
			QSize(newWidth, _available.height()),
			Qt::KeepAspectRatio).height();
	}
	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		p.fillRect(e->rect(), st::mediaviewBg);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		const auto scaled = scaledSize();
		const auto position = QPoint(
			(width() - scaled.width()) / 2,
			(height() - scaled.height()) / 2);
		p.drawImage(QRect(position + _offset, scaled), _image);
	}
	void wheelEvent(QWheelEvent *e) override {
		const auto delta = e->angleDelta().y();
		if (delta) {
			setZoom(_zoom * ((delta > 0) ? 1.25 : 0.8));
			e->accept();
		} else {
			e->ignore();
		}
	}
	void mouseDoubleClickEvent(QMouseEvent *e) override {
		if (e->button() == Qt::LeftButton) {
			setZoom((_zoom == 1.) ? 2. : 1.);
		}
	}
	void mousePressEvent(QMouseEvent *e) override {
		if (e->button() == Qt::LeftButton && _zoom > 1.) {
			_dragFrom = e->position().toPoint();
			setCursor(Qt::ClosedHandCursor);
		}
	}
	void mouseMoveEvent(QMouseEvent *e) override {
		if (_dragFrom) {
			const auto position = e->position().toPoint();
			_offset += position - *_dragFrom;
			_dragFrom = position;
			clampOffset();
			update();
		}
	}
	void mouseReleaseEvent(QMouseEvent *e) override {
		if (e->button() == Qt::LeftButton && _dragFrom) {
			_dragFrom.reset();
			setCursor(Qt::OpenHandCursor);
		}
	}

private:
	[[nodiscard]] QSize scaledSize() const {
		return _image.size().scaled(size(), Qt::KeepAspectRatio) * _zoom;
	}
	void setZoom(float64 zoom) {
		const auto next = std::clamp(zoom, 1., 5.);
		_offset *= next / _zoom;
		_zoom = next;
		clampOffset();
		setCursor((_zoom > 1.) ? Qt::OpenHandCursor : Qt::ArrowCursor);
		update();
	}
	void clampOffset() {
		const auto excess = scaledSize() - size();
		const auto x = std::max(0, excess.width() / 2);
		const auto y = std::max(0, excess.height() / 2);
		_offset = QPoint(
			std::clamp(_offset.x(), -x, x),
			std::clamp(_offset.y(), -y, y));
	}

	const QImage _image;
	const QSize _available;
	float64 _zoom = 1.;
	QPoint _offset;
	std::optional<QPoint> _dragFrom;
};

class VideoPreview final : public Ui::RpWidget {
public:
	VideoPreview(QWidget *parent, std::shared_ptr<QTemporaryFile> file, QSize available);
	void start();

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void resizeEvent(QResizeEvent *e) override;
	void keyPressEvent(QKeyEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;

private:
	void streamUpdate(Update &&update);
	void play(crl::time position, bool paused = false);
	void togglePlayback();
	void refreshControlState();
	void setVolume(float64 volume);
	[[nodiscard]] int controlsHeight() const;
	[[nodiscard]] QRect videoRect() const;
	[[nodiscard]] crl::time seekPosition(float64 fraction) const;

	const std::shared_ptr<QTemporaryFile> _file;
	const QSize _available;
	std::unique_ptr<Instance> _stream;
	QSize _videoSize;
	QImage _lastFrame;
	crl::time _duration = 0;
	crl::time _position = 0;
	float64 _volume = 1.;
	float64 _lastVolume = 1.;
	bool _failed = false;
	bool _finished = false;
	Ui::IconButton *_play = nullptr;
	Ui::IconButton *_mute = nullptr;
	Ui::MediaSlider *_seek = nullptr;
	Ui::MediaSlider *_volumeSlider = nullptr;
};

VideoPreview::VideoPreview(
	QWidget *parent,
	std::shared_ptr<QTemporaryFile> file,
	QSize available)
: RpWidget(parent)
, _file(std::move(file))
, _available(available)
, _volume(Core::App().settings().videoVolume())
, _lastVolume(_volume > 0. ? _volume : 1.) {
	setFocusPolicy(Qt::StrongFocus);
	_play = new Ui::IconButton(this, st::mediaviewPlayButton);
	_play->setClickedCallback([=] { togglePlayback(); });
	_mute = new Ui::IconButton(this, st::mediaviewVolumeToggle);
	_mute->setAccessibleName(tr::lng_settings_master_volume_notifications(tr::now));
	_mute->setClickedCallback([=] { setVolume(_volume ? 0. : _lastVolume); });
	_seek = new Ui::MediaSlider(this, st::mediaviewPlayback);
	_seek->setAlwaysDisplayMarker(true);
	_seek->setAccessibleName(tr::lng_shortcuts_media_play_pause(tr::now));
	_seek->setChangeProgressCallback([=](float64) { update(); });
	_seek->setChangeFinishedCallback([=](float64 value) {
		if (_stream && _duration > 0 && !_failed) {
			play(seekPosition(value), !_finished && _stream->paused());
		}
	});
	_volumeSlider = new Ui::MediaSlider(this, st::mediaviewPlayback);
	_volumeSlider->setAccessibleName(tr::lng_settings_master_volume_notifications(tr::now));
	_volumeSlider->setAlwaysDisplayMarker(true);
	_volumeSlider->setChangeProgressCallback([=](float64 value) {
		setVolume(value);
	});
	_volumeSlider->setValue(_volume);
	refreshControlState();
}

void VideoPreview::start() {
	if (_stream || _failed) {
		return;
	}
	auto loader = MakeFileLoader(_file->fileName());
	if (!loader || !loader->size()) {
		_failed = true;
		refreshControlState();
		return;
	}
	_stream = std::make_unique<Instance>(
		std::make_shared<Document>(std::move(loader)),
		nullptr);
	_stream->lockPlayer();
	_stream->player().updates(
	) | rpl::on_next_error([=](Update &&update) {
		streamUpdate(std::move(update));
	}, [=](Error) {
		_failed = true;
		refreshControlState();
	}, _stream->lifetime());
	play(0);
}

void VideoPreview::streamUpdate(Update &&update) {
	if (const auto info = std::get_if<Information>(&update.data)) {
		_videoSize = info->video.size;
		_duration = std::max({
			info->video.state.duration,
			info->audio.state.duration,
			crl::time(0) });
		if (_videoSize.isEmpty()) {
			_failed = true;
			_stream->pause();
		}
	} else if (const auto video = std::get_if<UpdateVideo>(&update.data)) {
		_position = video->position;
	} else if (std::holds_alternative<Finished>(update.data)) {
		_finished = true;
		_position = _duration;
	}
	refreshControlState();
}

void VideoPreview::play(crl::time position, bool paused) {
	_position = position;
	_finished = false;
	auto options = PlaybackOptions();
	options.position = position;
	options.volume = _volume;
	options.speed = std::clamp(Core::App().settings().videoPlaybackSpeed(), 0.5, 2.);
	options.hwAllowed = Core::App().settings().hardwareAcceleratedVideo();
	options.waitForMarkAsShown = true;
	_stream->play(options);
	if (paused) {
		_stream->pause();
	}
	refreshControlState();
}

void VideoPreview::togglePlayback() {
	if (!_stream || _failed) {
		return;
	} else if (_finished) {
		play(0);
	} else if (_stream->paused()) {
		_stream->resume();
	} else {
		_stream->pause();
	}
	refreshControlState();
}

void VideoPreview::refreshControlState() {
	const auto playing = _stream && !_failed && !_finished && !_stream->paused();
	_play->setIconOverride(
		playing ? &st::mediaviewPauseIcon : nullptr,
		playing ? &st::mediaviewPauseIconOver : nullptr);
	_play->setAccessibleName((playing
		? tr::lng_shortcuts_media_pause
		: tr::lng_shortcuts_media_play)(tr::now));
	_play->setDisabled(!_stream || _failed);
	_seek->setDisabled(!_duration || _failed);
	if (!_seek->isChanging()) {
		_seek->setValue(_duration > 0
			? std::clamp(float64(_position) / _duration, 0., 1.)
			: 0.);
	}
	_mute->setIconOverride(
		_volume ? &st::mediaviewVolumeIcon2 : &st::mediaviewVolumeIcon0,
		_volume ? &st::mediaviewVolumeIcon2Over : &st::mediaviewVolumeIcon0Over);
	update();
}

void VideoPreview::setVolume(float64 volume) {
	_volume = volume;
	if (volume > 0.) {
		_lastVolume = volume;
	}
	if (_stream) {
		_stream->setVolume(volume);
	}
	_volumeSlider->setValue(volume);
	Core::App().settings().setVideoVolume(volume);
	Core::App().saveSettingsDelayed();
	refreshControlState();
}

int VideoPreview::controlsHeight() const {
	return st::mediaviewControllerSize.height();
}

QRect VideoPreview::videoRect() const {
	return QRect(0, 0, width(), height() - controlsHeight());
}

crl::time VideoPreview::seekPosition(float64 fraction) const {
	return std::clamp(crl::time(fraction * _duration), crl::time(0), _duration - 1);
}

int VideoPreview::resizeGetHeight(int newWidth) {
	const auto videoHeight = std::min(newWidth * 9 / 16, _available.height());
	return videoHeight + controlsHeight();
}

void VideoPreview::resizeEvent(QResizeEvent *e) {
	RpWidget::resizeEvent(e);
	const auto top = videoRect().height();
	const auto play = st::mediaviewPlayButton.width;
	const auto mute = st::mediaviewVolumeToggle.width;
	const auto volume = st::mediaviewVolumeWidth;
	_play->setGeometry(0, top, play, st::mediaviewPlayButton.height);
	_mute->setGeometry(width() - volume - mute, top, mute, st::mediaviewVolumeToggle.height);
	_volumeSlider->setGeometry(width() - volume, top, volume, st::mediaviewPlayButton.height);
	_seek->setGeometry(
		st::mediaviewPlayProgressSkip,
		top + st::mediaviewPlaybackTop,
		std::max(0, width() - 2 * st::mediaviewPlayProgressSkip),
		controlsHeight() - st::mediaviewPlaybackTop);
}

void VideoPreview::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	p.fillRect(e->rect(), st::mediaviewBg);
	const auto area = videoRect();
	if (_stream && _stream->ready() && !_videoSize.isEmpty()) {
		const auto size = _videoSize.scaled(area.size(), Qt::KeepAspectRatio);
		auto request = FrameRequest();
		request.resize = size * style::DevicePixelRatio();
		request.outer = request.resize;
		if (auto frame = _stream->frame(request); !frame.isNull()) {
			_lastFrame = std::move(frame);
		}
		_stream->markFrameShown();
	}
	if (!_lastFrame.isNull()) {
		const auto size = _lastFrame.size().scaled(area.size(), Qt::KeepAspectRatio);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.drawImage(QRect(
			(area.width() - size.width()) / 2,
			(area.height() - size.height()) / 2,
			size.width(),
			size.height()), _lastFrame);
	} else {
		p.setPen(st::mediaviewPlayProgressLabel.textFg);
		p.drawText(area, Qt::AlignCenter, (_failed
			? tr::lng_bad_video
			: tr::lng_contacts_loading)(tr::now));
	}
	p.setFont(st::mediaviewPlayProgressLabel.font);
	p.setPen(st::mediaviewPlayProgressLabel.textFg);
	const auto position = (_duration > 0 && _seek->isChanging())
		? seekPosition(_seek->value())
		: _position;
	Ui::DrawTextLeft(
		p,
		st::mediaviewPlayButton.width,
		area.height() + st::mediaviewPlayProgressSkip,
		width(),
		Ui::FormatDurationText(std::max(crl::time(0), position) / 1000)
			+ u" / "_q + Ui::FormatDurationText(_duration / 1000));
}

void VideoPreview::keyPressEvent(QKeyEvent *e) {
	if (!e->modifiers() && e->key() == Qt::Key_Space) {
		togglePlayback();
	} else {
		e->ignore();
	}
}

void VideoPreview::mouseReleaseEvent(QMouseEvent *e) {
	if (e->button() == Qt::LeftButton && videoRect().contains(e->position().toPoint())) {
		togglePlayback();
	} else {
		e->ignore();
	}
}

} // namespace

void ShowPhoto(
		not_null<Window::SessionController*> controller,
		QString title,
		QImage image) {
	if (image.isNull()) {
		return;
	}
	const auto size = ViewerSize(controller);
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(title));
		box->setWidth(size.width());
		box->setNoContentMargin(true);
		box->addRow(
			object_ptr<PhotoPreview>(box, image, size),
			style::margins(),
			style::al_justify);
		box->addButton(tr::lng_close(), [=] { box->closeBox(); });
	}));
}

void ShowVideo(
		not_null<Window::SessionController*> controller,
		QString title,
		std::shared_ptr<QTemporaryFile> file) {
	if (!file) {
		return;
	}
	const auto size = ViewerSize(controller);
	controller->show(Box([=, file = std::move(file)](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(title));
		box->setWidth(size.width());
		box->setNoContentMargin(true);
		const auto preview = box->addRow(
			object_ptr<VideoPreview>(
				box,
				file,
				QSize(size.width(), std::max(1, size.height()
					- st::mediaviewControllerSize.height()))),
			style::margins(),
			style::al_justify);
		box->setFocusCallback([=] { preview->setFocus(); });
		box->setShowFinishedCallback([=] { preview->start(); });
		box->addButton(tr::lng_close(), [=] { box->closeBox(); });
	}));
}

} // namespace BlueBubbles
