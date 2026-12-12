#include "WaylandGrabber.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QDebug>
#include <QEventLoop>
#include <QGuiApplication>
#include <QScreen>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <optional>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

namespace {
const QString kPortalService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kRequestInterface = QStringLiteral("org.freedesktop.portal.Request");
constexpr int kPortalTimeoutMs = 120000; // allow time for the user to answer the share dialog

// Receives the org.freedesktop.portal.Request::Response signal of one portal call.
class PortalRequest : public QObject
{
	Q_OBJECT
public:
	bool received = false;
	uint code = 2; // 0 = success, 1 = cancelled by the user, 2 = other error
	QVariantMap results;
	QEventLoop loop;

public slots:
	void receive(uint responseCode, const QVariantMap &responseResults)
	{
		received = true;
		code = responseCode;
		results = responseResults;
		loop.quit();
	}
};

// Calls a portal method (whose last argument is an options dict) and waits for
// its asynchronous Response. Returns the response results on success.
std::optional<QVariantMap> callPortal(QDBusInterface &portal, const QString &method,
	QVariantList args, QVariantMap options = {})
{
	const QString token = QUuid::createUuid().toString(QUuid::Id128);
	options.insert(QStringLiteral("handle_token"), token);
	args << options;

	// Subscribe to the Response before calling so it cannot be missed.
	QDBusConnection bus = QDBusConnection::sessionBus();
	const QString sender = bus.baseService().mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
	const QString requestPath = QStringLiteral("%1/request/%2/%3").arg(kPortalPath, sender, token);
	PortalRequest request;
	const char *slot = SLOT(receive(uint,QVariantMap));
	if (!bus.connect(kPortalService, requestPath, kRequestInterface, QStringLiteral("Response"), &request, slot)) {
		qWarning() << "Wayland portal: cannot subscribe to" << requestPath;
		return std::nullopt;
	}

	const QDBusMessage reply = portal.callWithArgumentList(QDBus::Block, method, args);
	if (reply.type() == QDBusMessage::ErrorMessage) {
		qWarning() << "Wayland portal:" << method << "failed:" << reply.errorMessage();
	} else if (!request.received) {
		QTimer::singleShot(kPortalTimeoutMs, &request.loop, &QEventLoop::quit);
		request.loop.exec();
	}
	bus.disconnect(kPortalService, requestPath, kRequestInterface, QStringLiteral("Response"), &request, slot);

	if (reply.type() == QDBusMessage::ErrorMessage)
		return std::nullopt;
	if (request.code != 0) {
		qWarning() << "Wayland portal:" << method << (request.received ? "response code" : "timed out") << request.code;
		return std::nullopt;
	}
	return request.results;
}

struct PortalStream {
	uint nodeId = 0;
	QSize size; // optional, physical pixels
};

// Parses the first entry of the Start response's "streams" (signature a(ua{sv})).
PortalStream firstStream(const QVariantMap &results)
{
	PortalStream stream;
	const QDBusArgument streams = results.value(QStringLiteral("streams")).value<QDBusArgument>();
	streams.beginArray();
	if (!streams.atEnd()) {
		QVariantMap properties;
		streams.beginStructure();
		streams >> stream.nodeId >> properties;
		streams.endStructure();
		const QVariant size = properties.value(QStringLiteral("size")); // (ii)
		if (size.canConvert<QDBusArgument>()) {
			const QDBusArgument sizeArg = size.value<QDBusArgument>();
			int width = 0, height = 0;
			sizeArg.beginStructure();
			sizeArg >> width >> height;
			sizeArg.endStructure();
			stream.size = QSize(width, height);
		}
	}
	streams.endArray();
	return stream;
}

void logBusMessages(GstElement *pipeline)
{
	GstBus *bus = gst_element_get_bus(pipeline);
	while (GstMessage *message = gst_bus_pop_filtered(bus, GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING))) {
		GError *error = nullptr;
		gchar *debug = nullptr;
		if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
			gst_message_parse_error(message, &error, &debug);
		else
			gst_message_parse_warning(message, &error, &debug);
		qWarning() << "GStreamer" << GST_MESSAGE_TYPE_NAME(message) << (error ? error->message : "") << debug;
		g_clear_error(&error);
		g_free(debug);
		gst_message_unref(message);
	}
	gst_object_unref(bus);
}
} // namespace

WaylandGrabber::WaylandGrabber(QObject *parent, GrabberContext *context)
	: GrabberBase(parent, context)
{
	gst_init(nullptr, nullptr);
}

WaylandGrabber::~WaylandGrabber()
{
	stopScreenCast();
}

void WaylandGrabber::startGrabbing()
{
	if (!m_pipeline && !startScreenCast()) {
		qWarning() << Q_FUNC_INFO << "failed to start Wayland ScreenCast";
		stopScreenCast();
		return;
	}
	if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		qWarning() << Q_FUNC_INFO << "failed to start GStreamer pipeline";
		logBusMessages(m_pipeline);
		stopScreenCast();
		return;
	}
	GrabberBase::startGrabbing();
}

void WaylandGrabber::stopGrabbing()
{
	GrabberBase::stopGrabbing();
	// Pausing deactivates the PipeWire stream but keeps the portal session, so
	// resuming does not ask the user for permission again.
	if (m_pipeline)
		gst_element_set_state(m_pipeline, GST_STATE_PAUSED);
}

bool WaylandGrabber::startScreenCast()
{
	QDBusInterface portal(kPortalService, kPortalPath, QStringLiteral("org.freedesktop.portal.ScreenCast"));

	const auto created = callPortal(portal, QStringLiteral("CreateSession"), {},
		{{QStringLiteral("session_handle_token"), QUuid::createUuid().toString(QUuid::Id128)}});
	if (!created)
		return false;
	m_sessionPath = created->value(QStringLiteral("session_handle")).toString();
	const QVariant session = QVariant::fromValue(QDBusObjectPath(m_sessionPath));

	// types 1 = monitor, cursor_mode 1 = hidden
	if (!callPortal(portal, QStringLiteral("SelectSources"), {session},
			{{QStringLiteral("types"), 1u}, {QStringLiteral("multiple"), false}, {QStringLiteral("cursor_mode"), 1u}}))
		return false;
	const auto started = callPortal(portal, QStringLiteral("Start"), {session, QString()});
	if (!started)
		return false;
	const PortalStream stream = firstStream(*started);
	if (stream.nodeId == 0)
		return false;

	const QDBusMessage remote = portal.call(QStringLiteral("OpenPipeWireRemote"), session, QVariantMap());
	m_pipewireFd = remote.arguments().value(0).value<QDBusUnixFileDescriptor>();
	if (!m_pipewireFd.isValid()) {
		qWarning() << Q_FUNC_INFO << "OpenPipeWireRemote failed:" << remote.errorMessage();
		return false;
	}

	// Pin both capture dimensions: deriving the height from a width-only
	// constraint fails against PipeWire's size range (yields 960x1 frames).
	QSize source = stream.size;
	if (source.isEmpty())
		if (const QScreen *screen = QGuiApplication::primaryScreen())
			source = screen->size() * screen->devicePixelRatio();
	if (source.isEmpty())
		source = QSize(16, 9);
	m_captureSize = QSize(kCaptureWidth, qMax(2, qRound(kCaptureWidth * source.height() / (2.0 * source.width())) * 2));

	// Cap framerate directly on pipewiresrc so the compositor throttles capture
	// at the source (instead of exporting e.g. 4K@144Hz only to drop frames
	// downstream). keepalive-time and videorate are omitted because grabScreens()
	// already reuses the last frame when the screen is static.
	// use-bufferpool=false avoids stalling KWin's DMA-BUF buffer pool on AMD GPUs.
	// bilinear2 (multi-tap) averages all source pixels when shrinking, avoiding aliasing flicker.
	const QString description = QStringLiteral(
		"pipewiresrc fd=%1 path=%2 min-buffers=4 use-bufferpool=false ! "
		"video/x-raw,max-framerate=[1/1,%3/1] ! "
		"videoscale method=bilinear2 ! video/x-raw,width=%4,height=%5,pixel-aspect-ratio=1/1 ! "
		"videoconvert ! video/x-raw,format=BGRx ! "
		"appsink name=sink emit-signals=true sync=false max-buffers=2 drop=true")
		.arg(m_pipewireFd.fileDescriptor()).arg(stream.nodeId).arg(kCaptureFps)
		.arg(m_captureSize.width()).arg(m_captureSize.height());
	GError *error = nullptr;
	m_pipeline = gst_parse_launch(qPrintable(description), &error);
	if (error)
		qWarning() << Q_FUNC_INFO << "GStreamer pipeline:" << error->message;
	g_clear_error(&error);
	if (!m_pipeline)
		return false;

	GstElement *sink = gst_bin_get_by_name(GST_BIN(m_pipeline), "sink");
	// Runs on a GStreamer streaming thread.
	const auto onNewSample = +[](GstElement *appsink, WaylandGrabber *self) -> GstFlowReturn {
		if (GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(appsink))) {
			self->storeFrame(sample);
			gst_sample_unref(sample);
		}
		return GST_FLOW_OK;
	};
	g_signal_connect(sink, "new-sample", G_CALLBACK(onNewSample), this);
	gst_object_unref(sink);

	qInfo() << Q_FUNC_INFO << "PipeWire node" << stream.nodeId << "source" << source
		<< "capture" << m_captureSize << "@" << kCaptureFps << "fps";
	return true;
}

void WaylandGrabber::stopScreenCast()
{
	if (m_pipeline) {
		gst_element_set_state(m_pipeline, GST_STATE_NULL);
		gst_clear_object(&m_pipeline);
	}
	m_pipewireFd = QDBusUnixFileDescriptor();
	if (!m_sessionPath.isEmpty()) {
		QDBusConnection::sessionBus().call(QDBusMessage::createMethodCall(kPortalService, m_sessionPath,
			QStringLiteral("org.freedesktop.portal.Session"), QStringLiteral("Close")), QDBus::NoBlock);
		m_sessionPath.clear();
	}
	QMutexLocker locker(&m_frameMutex);
	m_latestFrame = QImage();
}

void WaylandGrabber::storeFrame(GstSample *sample)
{
	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstMapInfo map;
	if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ))
		return;
	const int stride = m_captureSize.width() * 4; // BGRx
	if (map.size >= gsize(stride) * m_captureSize.height()) {
		// Deep copy: the buffer is recycled once unmapped.
		QImage frame = QImage(map.data, m_captureSize.width(), m_captureSize.height(), stride, QImage::Format_RGB32).copy();
		QMutexLocker locker(&m_frameMutex);
		m_latestFrame = std::move(frame);
	}
	gst_buffer_unmap(buffer, &map);
}

// Returns the screen rect in the coordinate space of GrabWidget::deviceFrameGeometry():
// with Qt 6 (non-macOS) that keeps the logical origin but uses physical (DPR-scaled)
// sizes; with Qt 5 it is plain logical coordinates.
QRect WaylandGrabber::widgetSpaceGeometry(const QScreen *screen)
{
	const QRect logical = screen->geometry();
#if (QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)) && !defined(Q_OS_MACOS)
	return QRect(logical.topLeft(), logical.size() * screen->devicePixelRatio());
#else
	return logical;
#endif
}

QList<ScreenInfo> *WaylandGrabber::screensWithWidgets(QList<ScreenInfo> *result, const QList<GrabWidget *> &grabWidgets)
{
	result->clear();
	QScreen *screen = QGuiApplication::primaryScreen();
	if (!screen)
		return result;
	const QRect screenRect = widgetSpaceGeometry(screen);
	const bool hasWidgets = std::any_of(grabWidgets.cbegin(), grabWidgets.cend(), [&screenRect](const GrabWidget *widget) {
		return screenRect.intersects(widget->deviceFrameGeometry());
	});
	if (hasWidgets) {
		ScreenInfo info;
		info.handle = screen;
		info.rect = screenRect;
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
	return !screens.isEmpty();
}

GrabResult WaylandGrabber::grabScreens()
{
	if (m_pipeline)
		logBusMessages(m_pipeline);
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
		screen.imageWidth = m_grabFrame.width();
		screen.imageHeight = m_grabFrame.height();
		screen.bytesPerRow = m_grabFrame.bytesPerLine();
		screen.imgFormat = BufferFormatArgb;
	}
	return GrabResultOk;
}

#endif

#include "WaylandGrabber.moc"
