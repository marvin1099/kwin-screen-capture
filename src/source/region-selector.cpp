/*
 * obs-kwin-capture - Direct KWin screen capture for OBS Studio
 * Copyright (C) 2026 Marvin1099
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, version 3 of the License
 * only.
 */

#include "region-selector.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDBusMessage>
#include <QDBusUnixFileDescriptor>
#include <QDialog>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QRect>
#include <QScreen>
#include <QString>
#include <QVariantMap>
#include <QWindow>

#include <obs-module.h>

namespace obskwin::ui {

namespace {

constexpr const char kScreenshotService[] = "org.kde.KWin.ScreenShot2";
constexpr const char kScreenshotPath[] = "/org/kde/KWin/ScreenShot2";
constexpr const char kScreenshotInterface[] = "org.kde.KWin.ScreenShot2";
constexpr size_t kMaxScreenshotBytes = 512U * 1024U * 1024U;

class FileDescriptor {
public:
	explicit FileDescriptor(int value = -1) : value_(value) {}
	~FileDescriptor()
	{
		if (value_ >= 0)
			close(value_);
	}

	FileDescriptor(const FileDescriptor &) = delete;
	FileDescriptor &operator=(const FileDescriptor &) = delete;

	int get() const { return value_; }
	int release()
	{
		const int result = value_;
		value_ = -1;
		return result;
	}

private:
	int value_;
};

QScreen *find_screen(const std::string &output_name)
{
	for (QScreen *screen : QGuiApplication::screens()) {
		if (screen && screen->name().toStdString() == output_name)
			return screen;
	}
	return nullptr;
}

bool read_exact(int fd, char *destination, size_t size, std::string *error_out)
{
	size_t received = 0;
	while (received < size) {
		struct pollfd descriptor = {.fd = fd, .events = POLLIN, .revents = 0};
		const int ready = poll(&descriptor, 1, 15000);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			if (error_out)
				*error_out = std::string("Waiting for KWin's screenshot failed: ") + strerror(errno);
			return false;
		}
		if (ready == 0) {
			if (error_out)
				*error_out = "Timed out while reading KWin's monitor screenshot.";
			return false;
		}
		const ssize_t count = read(fd, destination + received, size - received);
		if (count < 0) {
			if (errno == EINTR)
				continue;
			if (error_out)
				*error_out = std::string("Reading KWin's screenshot failed: ") + strerror(errno);
			return false;
		}
		if (count == 0) {
			if (error_out)
				*error_out = "KWin closed the screenshot pipe before sending a complete image.";
			return false;
		}
		received += static_cast<size_t>(count);
	}
	return true;
}

std::optional<QImage> capture_output(const std::string &output_name, std::string *error_out)
{
	int pipe_fds[2] = {-1, -1};
	if (pipe2(pipe_fds, O_CLOEXEC) != 0) {
		if (error_out)
			*error_out = std::string("Could not create the screenshot pipe: ") + strerror(errno);
		return std::nullopt;
	}
	FileDescriptor reader(pipe_fds[0]);
	FileDescriptor writer(pipe_fds[1]);

	QDBusConnection bus = QDBusConnection::sessionBus();
	if (!bus.isConnected()) {
		if (error_out)
			*error_out = "The session D-Bus is unavailable; KWin cannot provide a monitor screenshot.";
		return std::nullopt;
	}

	QVariantMap options;
	options.insert(QStringLiteral("native-resolution"), true);
	options.insert(QStringLiteral("include-cursor"), false);

	QDBusUnixFileDescriptor descriptor;
	descriptor.giveFileDescriptor(writer.release());
	QDBusMessage request = QDBusMessage::createMethodCall(
		QString::fromLatin1(kScreenshotService), QString::fromLatin1(kScreenshotPath),
		QString::fromLatin1(kScreenshotInterface), QStringLiteral("CaptureScreen"));
	request << QString::fromStdString(output_name) << options << QVariant::fromValue(descriptor);

	const QDBusMessage reply = bus.call(request, QDBus::BlockWithGui, 15000);
	if (reply.type() == QDBusMessage::ErrorMessage || reply.arguments().isEmpty()) {
		if (error_out) {
			*error_out = reply.errorMessage().isEmpty()
					     ? "KWin did not return a screenshot. Check that ScreenShot2 is available and permitted."
					     : reply.errorMessage().toStdString();
		}
		return std::nullopt;
	}

	const QVariantMap metadata = qdbus_cast<QVariantMap>(reply.arguments().front());
	const uint32_t width = metadata.value(QStringLiteral("width")).toUInt();
	const uint32_t height = metadata.value(QStringLiteral("height")).toUInt();
	const uint32_t stride = metadata.value(QStringLiteral("stride")).toUInt();
	const uint32_t format_value = metadata.value(QStringLiteral("format")).toUInt();
	if (width == 0 || height == 0 || width > 32768 || height > 32768 || stride == 0 ||
	    static_cast<uint64_t>(stride) * height > kMaxScreenshotBytes) {
		if (error_out) {
			*error_out = "KWin returned screenshot metadata outside the supported limits (width=" +
				     std::to_string(width) + ", height=" + std::to_string(height) +
				     ", stride=" + std::to_string(stride) + ", format=" +
				     std::to_string(format_value) + ").";
		}
		return std::nullopt;
	}

	const auto format = static_cast<QImage::Format>(format_value);
	QImage image(static_cast<int>(width), static_cast<int>(height), format);
	if (image.isNull() || image.bytesPerLine() < 0 ||
	    static_cast<uint32_t>(image.bytesPerLine()) > stride) {
		if (error_out)
			*error_out = "KWin returned an unsupported screenshot pixel format.";
		return std::nullopt;
	}

	std::vector<char> pixels(static_cast<size_t>(stride) * height);
	if (!read_exact(reader.get(), pixels.data(), pixels.size(), error_out))
		return std::nullopt;

	const size_t row_bytes = static_cast<size_t>(image.bytesPerLine());
	for (uint32_t y = 0; y < height; ++y)
		std::memcpy(image.scanLine(static_cast<int>(y)), pixels.data() + static_cast<size_t>(y) * stride,
			    row_bytes);
	return image;
}

class RegionOverlay final : public QDialog {
public:
	RegionOverlay(QImage image, QScreen *screen) : image_(std::move(image))
	{
		setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
			       Qt::WindowStaysOnTopHint | Qt::ExpandedClientAreaHint);
		setWindowModality(Qt::ApplicationModal);
		setCursor(Qt::CrossCursor);
		setFocusPolicy(Qt::StrongFocus);
		setWindowState(Qt::WindowFullScreen);
		(void)winId();
		setScreenGeometry(screen);
	}

	QRect selected_region() const { return selection_; }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter painter(this);
		painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
		painter.drawImage(rect(), image_);

		const bool selection_visible = dragging_ && selection_.width() > 0 && selection_.height() > 0;
		const bool selection_complete = has_selection();
		const int dim_alpha = selection_complete ? 128 : 64;
		if (!selection_visible) {
			painter.fillRect(rect(), QColor(0, 0, 0, dim_alpha));
		} else {
			const QRect selection_rect = selection_.normalized();

			// Like Spectacle's CaptureOverlay.qml, keep a transparent hole in
			// the mask by painting four dim strips around the selection. This
			// avoids painting over (or tinting) the pixels the user selected.
			// Reference: https://invent.kde.org/plasma/spectacle/-/blob/master/src/Gui/CaptureOverlay.qml
			painter.fillRect(QRect(0, 0, width(), selection_rect.top()), QColor(0, 0, 0, dim_alpha));
			painter.fillRect(QRect(0, selection_rect.bottom() + 1, width(),
					       height() - selection_rect.bottom() - 1),
					 QColor(0, 0, 0, dim_alpha));
			painter.fillRect(QRect(0, selection_rect.top(), selection_rect.left(), selection_rect.height()),
					 QColor(0, 0, 0, dim_alpha));
			painter.fillRect(QRect(selection_rect.right() + 1, selection_rect.top(),
					       width() - selection_rect.right() - 1, selection_rect.height()),
					 QColor(0, 0, 0, dim_alpha));
			painter.setPen(QPen(Qt::white, 2));
			painter.drawRect(selection_rect);

			if (selection_complete) {
				const QString size_text =
					QStringLiteral("%1 × %2").arg(selection_rect.width()).arg(selection_rect.height());
				const QRect label_rect = selection_rect.adjusted(8, 8, -8, -8);
				painter.setPen(Qt::white);
				painter.drawText(label_rect, Qt::AlignLeft | Qt::AlignTop, size_text);
			}
		}

		if (!selection_visible) {
			painter.setPen(Qt::white);
			painter.setFont(QFont(QStringLiteral("sans-serif"), 14, QFont::DemiBold));
			const QString instruction = QString::fromUtf8(obs_module_text("Region.Select.Instruction"));
			const QFontMetrics metrics(painter.font());
			const QSize text_size = metrics.size(Qt::TextSingleLine, instruction);
			const QRect pill(rect().center() - QPoint(text_size.width() / 2, text_size.height() / 2) -
					 QPoint(16, 10),
					 text_size + QSize(32, 20));
			painter.setPen(Qt::NoPen);
			painter.setBrush(QColor(0, 0, 0, 180));
			painter.drawRoundedRect(pill, 12, 12);
			painter.setPen(Qt::white);
			painter.drawText(pill, Qt::AlignCenter, instruction);
		}
	}

	void mousePressEvent(QMouseEvent *event) override
	{
		if (event->button() != Qt::LeftButton)
			return;
		drag_start_ = bounded_point(event->position().toPoint());
		drag_current_ = drag_start_;
		dragging_ = true;
		selection_ = QRect(drag_start_, drag_current_);
		update();
	}

	void mouseMoveEvent(QMouseEvent *event) override
	{
		if (!dragging_)
			return;
		drag_current_ = bounded_point(event->position().toPoint());
		selection_ = QRect(drag_start_, drag_current_).normalized();
		update();
	}

	void mouseReleaseEvent(QMouseEvent *event) override
	{
		if (!dragging_ || event->button() != Qt::LeftButton)
			return;
		dragging_ = false;
		drag_current_ = bounded_point(event->position().toPoint());
		selection_ = QRect(drag_start_, drag_current_).normalized();
		if (selection_.width() >= 2 && selection_.height() >= 2)
			accept();
		update();
	}

	void keyPressEvent(QKeyEvent *event) override
	{
		if (event->key() == Qt::Key_Escape) {
			reject();
			return;
		}
		if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) && has_selection()) {
			accept();
			return;
		}
		QDialog::keyPressEvent(event);
	}

private:
	bool has_selection() const
	{
		return selection_.width() >= 2 && selection_.height() >= 2;
	}

	QPoint bounded_point(QPoint point) const
	{
		point.setX(std::clamp(point.x(), 0, std::max(0, width() - 1)));
		point.setY(std::clamp(point.y(), 0, std::max(0, height() - 1)));
		return point;
	}

	void setScreenGeometry(QScreen *screen)
	{
		const QRect geometry = screen->geometry();
		if (QWindow *window = windowHandle()) {
			window->setScreen(screen);
		}
		setGeometry(geometry);
	}

	QImage image_;
	QPoint drag_start_;
	QPoint drag_current_;
	QRect selection_;
	bool dragging_ = false;
};

} // namespace

std::optional<LogicalScreenSize> logical_screen_size(const std::string &output_name)
{
	QScreen *screen = find_screen(output_name);
	if (!screen)
		return std::nullopt;
	const QSize size = screen->geometry().size();
	if (size.width() <= 0 || size.height() <= 0)
		return std::nullopt;
	return LogicalScreenSize{.width = size.width(), .height = size.height()};
}

std::optional<CaptureRegion> select_region(const std::string &output_name, std::string *error_out)
{
	if (error_out)
		error_out->clear();

	QScreen *screen = find_screen(output_name);
	if (!screen) {
		if (error_out)
			*error_out = "OBS could not match the selected KWin output to a Qt screen.";
		return std::nullopt;
	}

	auto screenshot = capture_output(output_name, error_out);
	if (!screenshot)
		return std::nullopt;

	RegionOverlay overlay(std::move(*screenshot), screen);
	if (overlay.exec() != QDialog::Accepted)
		return std::nullopt;

	const QRect selected = overlay.selected_region().normalized();
	if (selected.width() < 2 || selected.height() < 2)
		return std::nullopt;
	return CaptureRegion{
		.x = selected.x(),
		.y = selected.y(),
		.width = static_cast<uint32_t>(selected.width()),
		.height = static_cast<uint32_t>(selected.height()),
	};
}

} // namespace obskwin::ui
