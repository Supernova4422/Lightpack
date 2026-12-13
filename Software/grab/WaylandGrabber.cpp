#include "WaylandGrabber.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include "GrabberContext.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDebug>
#include <QGuiApplication>
#include <QUuid>

#include <algorithm>
#include <optional>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>

namespace {
const QString kPortalService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kScreenCastInterface = QStringLiteral("org.freedesktop.portal.ScreenCast");
const QString kRequestInterface = QStringLiteral("org.freedesktop.portal.Request");
const QString kSessionInterface = QStringLiteral("org.freedesktop.portal.Session");
constexpr int kPortalTimeoutMs = 120000; // allow time for the user to answer the share dialog

struct PortalStream {
	quint32 nodeId = 0;
	std::optional<QPoint> position; // optional, compositor logical coordinates
	QSize size;                     // optional, compositor logical coordinates
};

bool readIntPair(const QVariant &value, int &first, int &second)
{
	if (!value.canConvert<QDBusArgument>())
		return false;
	const QDBusArgument arg = value.value<QDBusArgument>();
	qint32 a = 0, b = 0;
	arg.beginStructure();
	arg >> a >> b;
	arg.endStructure();
	first = a;
	second = b;
	return true;
}

// Parses the first entry of the Start response's "streams" (signature a(ua{sv})).
PortalStream firstStream(const QVariantMap &results)
{
	PortalStream stream;
	const QVariant streamsVar = results.value(QStringLiteral("streams"));
	if (!streamsVar.canConvert<QDBusArgument>())
		return stream;
	const QDBusArgument streams = streamsVar.value<QDBusArgument>();
	streams.beginArray();
	if (!streams.atEnd()) {
		QVariantMap properties;
		streams.beginStructure();
		streams >> stream.nodeId >> properties;
		streams.endStructure();
		int x = 0, y = 0;
		if (readIntPair(properties.value(QStringLiteral("position")), x, y))
			stream.position = QPoint(x, y);
		int width = 0, height = 0;
		if (readIntPair(properties.value(QStringLiteral("size")), width, height))
			stream.size = QSize(width, height);
	}
	streams.endArray();
	return stream;
}

// Returns the screen rect in the coordinate space of GrabWidget::deviceFrameGeometry():
// Qt 6 keeps the logical origin with DPR-scaled sizes; Qt 5 uses plain logical coordinates.
QRect widgetSpaceGeometry(const QScreen *screen)
{
	const QRect logical = screen->geometry();
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
	return QRect(logical.topLeft(), logical.size() * screen->devicePixelRatio());
#else
	return logical;
#endif
}

QScreen *matchScreen(const PortalStream &stream, const QList<GrabWidget *> *grabWidgets)
{
	const QList<QScreen *> screens = QGuiApplication::screens();
	if (screens.isEmpty())
		return nullptr;

	const auto hasWidgets = [grabWidgets](const QScreen *screen) {
		if (!grabWidgets)
			return false;
		const QRect logical = screen->geometry();
		return std::any_of(grabWidgets->cbegin(), grabWidgets->cend(), [&logical](const GrabWidget *widget) {
			return logical.intersects(widget->frameGeometry());
		});
	};

	if (stream.position && !stream.size.isEmpty()) {
		const QRect target(*stream.position, stream.size);
		for (QScreen *screen : screens) {
			if (screen->geometry() == target)
				return screen;
		}
	}
	if (stream.position) {
		for (QScreen *screen : screens) {
			if (screen->geometry().topLeft() == *stream.position)
				return screen;
		}
	}
	if (!stream.size.isEmpty()) {
		QScreen *sizeMatch = nullptr;
		for (QScreen *screen : screens) {
			const QSize logical = screen->size();
			const QSize physical = logical * screen->devicePixelRatio();
			if (logical == stream.size || physical == stream.size) {
				if (hasWidgets(screen))
					return screen;
				if (!sizeMatch)
					sizeMatch = screen;
			}
		}
		if (sizeMatch)
			return sizeMatch;
	}
	for (QScreen *screen : screens) {
		if (hasWidgets(screen))
			return screen;
	}
	return QGuiApplication::primaryScreen();
}

// Bounds the longest edge to maxDimension without upscaling smaller displays.
QSize captureSizeFor(const QSize &source, int maxDimension)
{
	if (source.isEmpty())
		return QSize(maxDimension, qMax(1, qRound(maxDimension * 9.0 / 16.0)));
	const int longest = qMax(source.width(), source.height());
	if (longest <= maxDimension)
		return source;
	const double scale = double(maxDimension) / longest;
	return QSize(qMax(1, qRound(source.width() * scale)), qMax(1, qRound(source.height() * scale)));
}

void updateScaleCaps(GstElement *pipeline, const QSize &target)
{
	if (!pipeline || !GST_IS_BIN(pipeline) || target.isEmpty())
		return;
	GstElement *filter = gst_bin_get_by_name(GST_BIN(pipeline), "scale_caps");
	if (!filter)
		return;
	GstCaps *current = nullptr;
	g_object_get(filter, "caps", &current, nullptr);
	gint w = 0, h = 0;
	if (current && gst_caps_get_size(current) > 0) {
		const GstStructure *s = gst_caps_get_structure(current, 0);
		gst_structure_get_int(s, "width", &w);
		gst_structure_get_int(s, "height", &h);
	}
	gst_clear_caps(&current);
	if (w != target.width() || h != target.height()) {
		GstCaps *caps = gst_caps_new_simple("video/x-raw",
			"width", G_TYPE_INT, target.width(),
			"height", G_TYPE_INT, target.height(),
			"pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
			nullptr);
		g_object_set(filter, "caps", caps, nullptr);
		gst_caps_unref(caps);
	}
	gst_object_unref(filter);
}

// Drains bus warnings/errors/EOS. Returns true if the stream hit a fatal error or EOS.
bool drainBusMessages(GstElement *pipeline)
{
	GstBus *bus = gst_element_get_bus(pipeline);
	if (!bus)
		return false;
	bool fatal = false;
	const auto filter = GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING | GST_MESSAGE_EOS);
	while (GstMessage *message = gst_bus_pop_filtered(bus, filter)) {
		const GstMessageType type = GST_MESSAGE_TYPE(message);
		if (type == GST_MESSAGE_EOS) {
			qInfo() << "GStreamer EOS: Wayland PipeWire stream ended";
			fatal = true;
		} else {
			GError *error = nullptr;
			gchar *debug = nullptr;
			if (type == GST_MESSAGE_ERROR) {
				gst_message_parse_error(message, &error, &debug);
				fatal = true;
			} else {
				gst_message_parse_warning(message, &error, &debug);
			}
			qWarning() << "GStreamer" << GST_MESSAGE_TYPE_NAME(message)
					   << (error ? error->message : "") << (debug ? debug : "");
			g_clear_error(&error);
			g_free(debug);
		}
		gst_message_unref(message);
	}
	gst_object_unref(bus);
	return fatal;
}
} // namespace

WaylandGrabber::WaylandGrabber(QObject *parent, GrabberContext *context)
	: GrabberBase(parent, context)
{
	m_portalTimeout.setSingleShot(true);
	connect(&m_portalTimeout, &QTimer::timeout, this, [this]() {
		qWarning() << "Wayland portal: timed out waiting for response";
		stopScreenCast();
	});
}

WaylandGrabber::~WaylandGrabber()
{
	stopScreenCast();
}

void WaylandGrabber::startGrabbing()
{
	if (m_step != HandshakeStep::Idle)
		return;
	if (m_pipeline && drainBusMessages(m_pipeline))
		stopScreenCast();
	if (!m_pipeline) {
		startScreenCast();
		return;
	}
	if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		qWarning() << Q_FUNC_INFO << "failed to start GStreamer pipeline";
		drainBusMessages(m_pipeline);
		stopScreenCast();
		return;
	}
	GrabberBase::startGrabbing();
}

void WaylandGrabber::stopGrabbing()
{
	GrabberBase::stopGrabbing();
	if (m_step != HandshakeStep::Idle) {
		stopScreenCast();
		return;
	}
	// Pausing deactivates the PipeWire stream but keeps the portal session, so
	// resuming does not ask the user for permission again.
	if (m_pipeline)
		gst_element_set_state(m_pipeline, GST_STATE_PAUSED);
}

bool WaylandGrabber::isGrabbingStarted() const
{
	return m_step != HandshakeStep::Idle || GrabberBase::isGrabbingStarted();
}

void WaylandGrabber::startScreenCast()
{
	if (!gst_is_initialized()) {
		GError *initError = nullptr;
		if (!gst_init_check(nullptr, nullptr, &initError)) {
			qWarning() << Q_FUNC_INFO << "GStreamer init failed:" << (initError ? initError->message : "unknown error");
			g_clear_error(&initError);
			return;
		}
	}

	++m_generation;
	callPortalAsync(HandshakeStep::CreateSession, QStringLiteral("CreateSession"), {},
		{{QStringLiteral("session_handle_token"), QUuid::createUuid().toString(QUuid::Id128)}});
}

void WaylandGrabber::callPortalAsync(HandshakeStep step, const QString &method,
	QVariantList args, QVariantMap options)
{
	QDBusConnection bus = QDBusConnection::sessionBus();
	const QString baseService = bus.baseService();
	if (!bus.isConnected() || baseService.size() < 2) {
		qWarning() << Q_FUNC_INFO << "D-Bus session bus is not connected";
		stopScreenCast();
		return;
	}

	const QString token = QUuid::createUuid().toString(QUuid::Id128);
	options.insert(QStringLiteral("handle_token"), token);
	args << options;

	// Subscribe to the Response before calling so it cannot be missed.
	const QString sender = baseService.mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
	const QString requestPath = QStringLiteral("%1/request/%2/%3").arg(kPortalPath, sender, token);
	if (!bus.connect(kPortalService, requestPath, kRequestInterface, QStringLiteral("Response"),
			this, SLOT(onPortalResponse(uint,QVariantMap)))) {
		qWarning() << "Wayland portal: cannot subscribe to" << requestPath;
		stopScreenCast();
		return;
	}

	m_step = step;
	m_pendingRequestPath = requestPath;
	m_portalTimeout.start(kPortalTimeoutMs);

	QDBusMessage call = QDBusMessage::createMethodCall(kPortalService, kPortalPath, kScreenCastInterface, method);
	call.setArguments(args);
	const quint64 generation = m_generation;
	auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(call), this);
	connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, generation, step, method]() {
		watcher->deleteLater();
		const QDBusMessage reply = watcher->reply();
		if (generation != m_generation || m_step != step)
			return;
		if (reply.type() != QDBusMessage::ReplyMessage) {
			qWarning() << "Wayland portal:" << method << "failed:" << reply.errorMessage();
			stopScreenCast();
			return;
		}
		const QString actualPath = reply.arguments().value(0).value<QDBusObjectPath>().path();
		if (!actualPath.isEmpty() && actualPath != m_pendingRequestPath) {
			QDBusConnection sessionBus = QDBusConnection::sessionBus();
			sessionBus.disconnect(kPortalService, m_pendingRequestPath, kRequestInterface,
				QStringLiteral("Response"), this, SLOT(onPortalResponse(uint,QVariantMap)));
			m_pendingRequestPath = actualPath;
			if (!sessionBus.connect(kPortalService, m_pendingRequestPath, kRequestInterface,
					QStringLiteral("Response"), this, SLOT(onPortalResponse(uint,QVariantMap)))) {
				qWarning() << "Wayland portal: cannot subscribe to" << m_pendingRequestPath;
				stopScreenCast();
			}
		}
	});
}

void WaylandGrabber::cancelPendingRequest(bool closeRemote)
{
	m_portalTimeout.stop();
	if (!m_pendingRequestPath.isEmpty()) {
		QDBusConnection bus = QDBusConnection::sessionBus();
		bus.disconnect(kPortalService, m_pendingRequestPath, kRequestInterface,
			QStringLiteral("Response"), this, SLOT(onPortalResponse(uint,QVariantMap)));
		if (closeRemote) {
			bus.send(QDBusMessage::createMethodCall(kPortalService, m_pendingRequestPath,
				kRequestInterface, QStringLiteral("Close")));
		}
		m_pendingRequestPath.clear();
	}
}

void WaylandGrabber::onPortalResponse(uint code, const QVariantMap &results)
{
	const HandshakeStep step = m_step;
	if (step == HandshakeStep::Idle)
		return;
	cancelPendingRequest(false);

	if (code != 0) {
		qWarning() << "Wayland portal: response code" << code;
		stopScreenCast();
		return;
	}

	switch (step) {
	case HandshakeStep::CreateSession: {
		const QVariant handle = results.value(QStringLiteral("session_handle"));
		m_sessionPath = handle.userType() == qMetaTypeId<QDBusObjectPath>()
			? handle.value<QDBusObjectPath>().path()
			: handle.toString();
		if (m_sessionPath.isEmpty()) {
			qWarning() << Q_FUNC_INFO << "CreateSession returned empty session_handle";
			stopScreenCast();
			return;
		}
		QDBusConnection::sessionBus().connect(kPortalService, m_sessionPath, kSessionInterface,
			QStringLiteral("Closed"), this, SLOT(onSessionClosed(QVariantMap)));

		// types 1 = monitor, cursor_mode 1 = hidden
		const QVariant session = QVariant::fromValue(QDBusObjectPath(m_sessionPath));
		callPortalAsync(HandshakeStep::SelectSources, QStringLiteral("SelectSources"), {session},
			{{QStringLiteral("types"), 1u}, {QStringLiteral("multiple"), false}, {QStringLiteral("cursor_mode"), 1u}});
		break;
	}
	case HandshakeStep::SelectSources: {
		const QVariant session = QVariant::fromValue(QDBusObjectPath(m_sessionPath));
		callPortalAsync(HandshakeStep::Start, QStringLiteral("Start"), {session, QString()});
		break;
	}
	case HandshakeStep::Start: {
		const PortalStream stream = firstStream(results);
		if (stream.nodeId == 0) {
			qWarning() << Q_FUNC_INFO << "Start returned no PipeWire stream";
			stopScreenCast();
			return;
		}
		m_screen = matchScreen(stream, _context ? _context->grabWidgets : nullptr);

		QDBusConnection bus = QDBusConnection::sessionBus();
		if (!bus.isConnected()) {
			qWarning() << Q_FUNC_INFO << "D-Bus session bus is not connected";
			stopScreenCast();
			return;
		}
		m_step = HandshakeStep::OpenPipeWireRemote;
		m_portalTimeout.start(kPortalTimeoutMs);

		QDBusMessage call = QDBusMessage::createMethodCall(
			kPortalService, kPortalPath, kScreenCastInterface, QStringLiteral("OpenPipeWireRemote"));
		call.setArguments({QVariant::fromValue(QDBusObjectPath(m_sessionPath)), QVariantMap()});
		const quint64 generation = m_generation;
		auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(call), this);
		connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, generation, stream]() {
			watcher->deleteLater();
			const QDBusMessage reply = watcher->reply();
			if (generation != m_generation || m_step != HandshakeStep::OpenPipeWireRemote)
				return;
			m_portalTimeout.stop();
			m_step = HandshakeStep::Idle;
			if (reply.type() != QDBusMessage::ReplyMessage) {
				qWarning() << Q_FUNC_INFO << "OpenPipeWireRemote failed:" << reply.errorMessage();
				stopScreenCast();
				return;
			}
			m_pipewireFd = reply.arguments().value(0).value<QDBusUnixFileDescriptor>();
			if (!m_pipewireFd.isValid()) {
				qWarning() << Q_FUNC_INFO << "OpenPipeWireRemote returned invalid fd";
				stopScreenCast();
				return;
			}
			if (!startPipeline(stream.nodeId, stream.size)) {
				stopScreenCast();
				return;
			}
			GrabberBase::startGrabbing();
		});
		break;
	}
	case HandshakeStep::Idle:
	case HandshakeStep::OpenPipeWireRemote:
		break;
	}
}

void WaylandGrabber::onSessionClosed(const QVariantMap &details)
{
	Q_UNUSED(details);
	qInfo() << Q_FUNC_INFO << "Wayland ScreenCast session closed by portal";
	if (!m_sessionPath.isEmpty()) {
		QDBusConnection::sessionBus().disconnect(kPortalService, m_sessionPath, kSessionInterface,
			QStringLiteral("Closed"), this, SLOT(onSessionClosed(QVariantMap)));
		m_sessionPath.clear();
	}
	GrabberBase::stopGrabbing();
	stopScreenCast();
}

bool WaylandGrabber::startPipeline(quint32 nodeId, const QSize &streamSize)
{
	// Pin both capture dimensions: deriving the height from a width-only
	// constraint fails against PipeWire's size range (yields 960x1 frames).
	const QSize source = m_screen ? widgetSpaceGeometry(m_screen).size() : streamSize;
	const QSize captureSize = captureSizeFor(source, kCaptureMaxDimension);

	// Cap framerate directly on pipewiresrc so the compositor throttles capture
	// at the source (instead of exporting e.g. 4K@144Hz only to drop frames
	// downstream), with an uncapped fallback for streams advertising max-framerate=0/1.
	// keepalive-time and videorate are omitted because grabScreens() reuses the last frame.
	// bilinear2 (multi-tap) averages all source pixels when shrinking, avoiding aliasing flicker;
	// add-borders=false prevents black bars on rounded aspect ratios or rotations.
	const QString description = QStringLiteral(
		"pipewiresrc name=src fd=%1 path=%2 min-buffers=4 ! "
		"capsfilter caps=\"video/x-raw,max-framerate=[1/1,%3/1];video/x-raw\" ! "
		"videoscale method=bilinear2 add-borders=false ! "
		"capsfilter name=scale_caps caps=\"video/x-raw,width=%4,height=%5,pixel-aspect-ratio=1/1\" ! "
		"videoconvert ! video/x-raw,format=BGRx ! "
		"appsink name=sink emit-signals=false sync=false max-buffers=1 drop=true")
		.arg(m_pipewireFd.fileDescriptor()).arg(nodeId).arg(kCaptureFps)
		.arg(captureSize.width()).arg(captureSize.height());

	GError *error = nullptr;
	m_pipeline = gst_parse_launch(description.toUtf8().constData(), &error);
	if (error || !m_pipeline || !GST_IS_BIN(m_pipeline)) {
		qWarning() << Q_FUNC_INFO << "GStreamer pipeline:" << (error ? error->message : "invalid pipeline");
		g_clear_error(&error);
		return false;
	}

	// Avoid stalling KWin's DMA-BUF buffer pool on AMD GPUs when supported by pipewiresrc.
	if (GstElement *src = gst_bin_get_by_name(GST_BIN(m_pipeline), "src")) {
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(src), "use-bufferpool"))
			g_object_set(src, "use-bufferpool", FALSE, nullptr);
		gst_object_unref(src);
	}

	GstElement *sink = gst_bin_get_by_name(GST_BIN(m_pipeline), "sink");
	if (!sink || !GST_IS_APP_SINK(sink)) {
		qWarning() << Q_FUNC_INFO << "missing appsink element in GStreamer pipeline";
		gst_clear_object(&sink);
		return false;
	}
	GstAppSinkCallbacks callbacks = {};
	// Runs on a GStreamer streaming thread.
	callbacks.new_sample = [](GstAppSink *appsink, gpointer userData) -> GstFlowReturn {
		auto *self = static_cast<WaylandGrabber *>(userData);
		if (GstSample *sample = gst_app_sink_pull_sample(appsink)) {
			self->storeFrame(sample);
			gst_sample_unref(sample);
		}
		return GST_FLOW_OK;
	};
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, this, nullptr);
	gst_object_unref(sink);

	if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		qWarning() << Q_FUNC_INFO << "failed to start GStreamer pipeline";
		drainBusMessages(m_pipeline);
		return false;
	}

	qInfo() << Q_FUNC_INFO << "PipeWire node" << nodeId << "source" << source
			<< "capture" << captureSize << "@" << kCaptureFps << "fps";
	return true;
}

void WaylandGrabber::stopScreenCast()
{
	++m_generation;
	m_step = HandshakeStep::Idle;
	cancelPendingRequest(true);
	if (m_pipeline) {
		gst_element_set_state(m_pipeline, GST_STATE_NULL);
		gst_clear_object(&m_pipeline);
	}
	m_pipewireFd = QDBusUnixFileDescriptor();
	m_screen.clear();
	_screensWithWidgets.clear();
	if (!m_sessionPath.isEmpty()) {
		QDBusConnection bus = QDBusConnection::sessionBus();
		bus.disconnect(kPortalService, m_sessionPath, kSessionInterface,
			QStringLiteral("Closed"), this, SLOT(onSessionClosed(QVariantMap)));
		bus.send(QDBusMessage::createMethodCall(kPortalService, m_sessionPath,
			kSessionInterface, QStringLiteral("Close")));
		m_sessionPath.clear();
	}
	{
		QMutexLocker locker(&m_frameMutex);
		m_latestFrame = QImage();
	}
	m_grabFrame = QImage();
}

void WaylandGrabber::storeFrame(GstSample *sample)
{
	GstCaps *caps = gst_sample_get_caps(sample);
	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstVideoInfo info;
	if (!caps || !buffer || !gst_video_info_from_caps(&info, caps))
		return;
	GstVideoFrame videoFrame;
	if (!gst_video_frame_map(&videoFrame, &info, buffer, GST_MAP_READ))
		return;
	const int width = GST_VIDEO_FRAME_WIDTH(&videoFrame);
	const int height = GST_VIDEO_FRAME_HEIGHT(&videoFrame);
	const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&videoFrame, 0);
	const auto *data = static_cast<const uchar *>(GST_VIDEO_FRAME_PLANE_DATA(&videoFrame, 0));
	if (GST_VIDEO_FRAME_FORMAT(&videoFrame) == GST_VIDEO_FORMAT_BGRx
			&& width > 0 && height > 0 && stride >= width * 4 && data) {
		// Deep copy: the buffer is recycled once unmapped, and copy() packs rows tightly.
		QImage frame = QImage(data, width, height, stride, QImage::Format_RGB32).copy();
		QMutexLocker locker(&m_frameMutex);
		m_latestFrame = std::move(frame);
	}
	gst_video_frame_unmap(&videoFrame);
}

QList<ScreenInfo> *WaylandGrabber::screensWithWidgets(QList<ScreenInfo> *result, const QList<GrabWidget *> &grabWidgets)
{
	result->clear();
	QScreen *screen = m_screen ? m_screen.data() : QGuiApplication::primaryScreen();
	if (!screen)
		return result;
	const QRect logicalRect = screen->geometry();
	const bool hasWidgets = std::any_of(grabWidgets.cbegin(), grabWidgets.cend(), [&logicalRect](const GrabWidget *widget) {
		return logicalRect.intersects(widget->frameGeometry());
	});
	if (hasWidgets) {
		ScreenInfo info;
		info.handle = screen;
		info.rect = widgetSpaceGeometry(screen);
		result->append(info);
	}
	return result;
}

bool WaylandGrabber::reallocate(const QList<ScreenInfo> &screens)
{
	_screensWithWidgets.clear();
	for (const ScreenInfo &screen : screens) {
		GrabbedScreen grabbed;
		grabbed.screenInfo = screen;
		_screensWithWidgets.append(grabbed);
	}
	if (screens.isEmpty())
		return false;
	if (m_pipeline)
		updateScaleCaps(m_pipeline, captureSizeFor(screens.first().rect.size(), kCaptureMaxDimension));
	return true;
}

GrabResult WaylandGrabber::grabScreens()
{
	if (!m_pipeline || drainBusMessages(m_pipeline)) {
		GrabberBase::stopGrabbing();
		stopScreenCast();
		return GrabResultError;
	}
	{
		QMutexLocker locker(&m_frameMutex);
		m_grabFrame = m_latestFrame; // implicitly shared, no pixel copy
	}
	if (m_grabFrame.isNull())
		return GrabResultFrameNotReady;

	for (GrabbedScreen &screen : _screensWithWidgets) {
		const int screenWidth = screen.screenInfo.rect.width();
		screen.scale = screenWidth > 0 ? double(m_grabFrame.width()) / screenWidth : 1.0;
		screen.imgData = m_grabFrame.constBits();
		screen.imgDataSize = size_t(m_grabFrame.sizeInBytes());
		screen.bytesPerRow = m_grabFrame.bytesPerLine();
		screen.imgFormat = BufferFormatArgb;
	}
	return GrabResultOk;
}

#endif
