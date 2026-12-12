#include "WaylandGrabber.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QEventLoop>
#include <QGuiApplication>
#include <QScreen>
#include <QTimer>
#include <QUuid>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include "src/debug.h"

namespace {
struct PortalResponse {
	uint response = 2;
	QVariantMap results;
};

class PortalRequest : public QObject
{
	Q_OBJECT
public:
	PortalResponse response;
	QEventLoop loop;

public slots:
	void receive(uint code, const QVariantMap &results)
	{
		response.response = code;
		response.results = results;
		loop.quit();
	}
};

PortalResponse callPortal(QDBusInterface &portal, const QString &method, const QList<QVariant> &arguments)
{
	PortalRequest request;
	QString token;
	for (const QVariant &argument : arguments) {
		const QVariantMap options = argument.toMap();
		if (options.contains(QStringLiteral("handle_token")))
			token = options.value(QStringLiteral("handle_token")).toString();
	}
	const QString sender = QDBusConnection::sessionBus().baseService().mid(1).replace('.', '_');
	const QString expectedPath = token.isEmpty() ? QString() : QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
	const bool connected = !expectedPath.isEmpty() && QDBusConnection::sessionBus().connect(
		QStringLiteral("org.freedesktop.portal.Desktop"), expectedPath,
		QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"),
		&request, SLOT(receive(uint,QVariantMap)));
	const QDBusMessage reply = portal.callWithArgumentList(QDBus::Block, method, arguments);
	if (reply.type() == QDBusMessage::ErrorMessage || reply.arguments().isEmpty()) {
		qWarning() << "Wayland portal request failed:" << reply.errorName() << reply.errorMessage();
		return request.response;
	}

	if (!connected) {
		qWarning() << "Wayland portal response connection failed:" << expectedPath;
		return request.response;
	}

	if (request.response.response == 2) {
		QTimer::singleShot(30000, &request.loop, &QEventLoop::quit);
		request.loop.exec();
	}
	QDBusConnection::sessionBus().disconnect(
		QStringLiteral("org.freedesktop.portal.Desktop"), expectedPath,
		QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"),
		&request, SLOT(receive(uint,QVariantMap)));
	return request.response;
}
}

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
		return;
	}
	GrabberBase::startGrabbing();
}

void WaylandGrabber::stopGrabbing()
{
	GrabberBase::stopGrabbing();
}

bool WaylandGrabber::startScreenCast()
{
	QDBusInterface portal(QStringLiteral("org.freedesktop.portal.Desktop"),
		QStringLiteral("/org/freedesktop/portal/desktop"),
		QStringLiteral("org.freedesktop.portal.ScreenCast"), QDBusConnection::sessionBus());

	QVariantMap createOptions;
	const QString createToken = QUuid::createUuid().toString(QUuid::Id128);
	createOptions.insert(QStringLiteral("session_handle_token"), createToken);
	createOptions.insert(QStringLiteral("handle_token"), QUuid::createUuid().toString(QUuid::Id128));
	PortalResponse created = callPortal(portal, QStringLiteral("CreateSession"),
		QList<QVariant>() << QVariant::fromValue(createOptions));
	if (created.response != 0)
		return false;

	const QVariant sessionValue = created.results.value(QStringLiteral("session_handle"));
	QString session;
	if (sessionValue.canConvert<QDBusObjectPath>())
		session = sessionValue.value<QDBusObjectPath>().path();
	if (session.isEmpty())
		session = sessionValue.toString();
	QVariantMap selectOptions;
	selectOptions.insert(QStringLiteral("handle_token"), QUuid::createUuid().toString(QUuid::Id128));
	selectOptions.insert(QStringLiteral("types"), uint(1));
	selectOptions.insert(QStringLiteral("multiple"), false);
	selectOptions.insert(QStringLiteral("cursor_mode"), uint(1));
	PortalResponse selected = callPortal(portal, QStringLiteral("SelectSources"),
		QList<QVariant>() << QVariant::fromValue(QDBusObjectPath(session)) << QVariant::fromValue(selectOptions));
	if (selected.response != 0)
		return false;

	QVariantMap startOptions;
	startOptions.insert(QStringLiteral("handle_token"), QUuid::createUuid().toString(QUuid::Id128));
	PortalResponse started = callPortal(portal, QStringLiteral("Start"),
		QList<QVariant>() << QVariant::fromValue(QDBusObjectPath(session)) << QVariant(QString()) << QVariant::fromValue(startOptions));
	if (started.response != 0)
		return false;

	const QVariant streamsValue = started.results.value(QStringLiteral("streams"));
	const QDBusArgument &streams = streamsValue.value<QDBusArgument>();
	QSize streamSize;
	streams.beginArray();
	if (!streams.atEnd()) {
		streams.beginStructure();
		streams >> m_nodeId;
		QVariantMap properties;
		streams >> properties;
		streams.endStructure();
		// Optional stream property "size" (ii): source size in physical pixels.
		const QVariant sizeValue = properties.value(QStringLiteral("size"));
		if (sizeValue.canConvert<QDBusArgument>()) {
			const QDBusArgument sizeArg = sizeValue.value<QDBusArgument>();
			int width = 0;
			int height = 0;
			sizeArg.beginStructure();
			sizeArg >> width >> height;
			sizeArg.endStructure();
			streamSize = QSize(width, height);
		}
	}
	streams.endArray();
	if (m_nodeId == 0)
		return false;

	QDBusMessage remoteReply = portal.call(QStringLiteral("OpenPipeWireRemote"),
		QDBusObjectPath(session), QVariantMap());
	if (remoteReply.type() == QDBusMessage::ErrorMessage || remoteReply.arguments().isEmpty())
		return false;
	const QDBusUnixFileDescriptor remote = remoteReply.arguments().first().value<QDBusUnixFileDescriptor>();
	if (!remote.isValid())
		return false;

	QScreen *screen = QGuiApplication::primaryScreen();
	if (!screen)
		return false;
	// Source size: prefer what the portal reports, else the screen's physical size.
	QSize sourceSize = streamSize;
	if (!sourceSize.isValid() || sourceSize.isEmpty()) {
		const qreal dpr = screen->devicePixelRatio();
		sourceSize = QSize(qRound(screen->geometry().width() * dpr), qRound(screen->geometry().height() * dpr));
	}
	if (sourceSize.isEmpty())
		sourceSize = QSize(16, 9);

	// Target size: fixed width, height from the source aspect ratio (even, >= 2).
	// Both dimensions are pinned explicitly: PipeWire offers a size *range*, and
	// letting videoscale fixate the height from a width-only constraint fails
	// ("integer overflow", yielding 960x1 frames).
	m_frameWidth = kCaptureWidth;
	m_frameHeight = qMax(2, qRound(static_cast<double>(kCaptureWidth) * sourceSize.height() / sourceSize.width() / 2.0) * 2);
	qInfo() << Q_FUNC_INFO << "source size" << sourceSize << (streamSize.isValid() ? "(portal)" : "(screen)")
		<< "capture size" << m_frameWidth << "x" << m_frameHeight << "@" << kCaptureFps << "fps";

	// LED colors are averages over large screen regions, so full-resolution
	// frames (e.g. 4K) are wasted work: downscale and limit the framerate in
	// GStreamer before frames reach Prismatik. GrabberBase derives the capture
	// scale from the delivered frame width. bilinear2 (multi-tap)
	// averages every source pixel when shrinking, avoiding aliasing flicker.
	GError *error = nullptr;
	const QString pipelineDescription = QStringLiteral(
		"pipewiresrc fd=%1 path=%2 keepalive-time=100 min-buffers=2 ! "
		"videorate drop-only=true ! video/x-raw,framerate=%3/1 ! "
		"videoscale method=bilinear2 ! video/x-raw,width=%4,height=%5,pixel-aspect-ratio=1/1 ! "
		"videoconvert ! video/x-raw,format=BGRx ! "
		"appsink name=prismatik_sink emit-signals=true sync=false max-buffers=2 drop=true")
		.arg(remote.fileDescriptor()).arg(m_nodeId).arg(kCaptureFps).arg(m_frameWidth).arg(m_frameHeight);
	m_pipeline = gst_parse_launch(pipelineDescription.toUtf8().constData(), &error);
	if (!m_pipeline) {
		qWarning() << Q_FUNC_INFO << "failed to create GStreamer pipeline:" << (error ? error->message : "unknown error");
		if (error)
			g_error_free(error);
		return false;
	}

	m_sink = gst_bin_get_by_name(GST_BIN(m_pipeline), "prismatik_sink");
	if (!m_sink) {
		qWarning() << Q_FUNC_INFO << "pipeline has no appsink";
		gst_object_unref(m_pipeline);
		m_pipeline = nullptr;
		return false;
	}
	g_signal_connect(m_sink, "new-sample", G_CALLBACK(onGStreamerFrame), this);
	const GstStateChangeReturn state = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
	GstState currentState = GST_STATE_NULL;
	const GstStateChangeReturn waitState = gst_element_get_state(m_pipeline, &currentState, nullptr, 5 * GST_SECOND);
	qInfo() << Q_FUNC_INFO << "started GStreamer pipeline for PipeWire node" << m_nodeId
		<< "state change" << state << "current state" << currentState << "wait result" << waitState;
	return state != GST_STATE_CHANGE_FAILURE;
}

void WaylandGrabber::stopScreenCast()
{
	if (m_pipeline)
		gst_element_set_state(m_pipeline, GST_STATE_NULL);
	if (m_sink)
		gst_object_unref(m_sink);
	if (m_pipeline)
		gst_object_unref(m_pipeline);
	m_sink = nullptr;
	m_pipeline = nullptr;
}

int WaylandGrabber::onGStreamerFrame(GstElement *sink, WaylandGrabber *grabber)
{
	GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
	if (!sample)
		return 0;
	grabber->processGStreamerFrame(sample);
	gst_sample_unref(sample);
	return 0;
}

void WaylandGrabber::processGStreamerFrame(GstSample *sample)
{
	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstMapInfo map;
	if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ))
		return;
	int frameWidth = m_frameWidth;
	int frameHeight = m_frameHeight;
	GstCaps *caps = gst_sample_get_caps(sample);
	if (caps && gst_caps_get_size(caps) > 0) {
		const GstStructure *structure = gst_caps_get_structure(caps, 0);
		gst_structure_get_int(structure, "width", &frameWidth);
		gst_structure_get_int(structure, "height", &frameHeight);
	}
	const gsize requiredSize = static_cast<gsize>(frameWidth) * frameHeight * 4;
	if (map.size < requiredSize) {
		qWarning() << Q_FUNC_INFO << "short GStreamer frame:" << map.size << "expected" << requiredSize;
		gst_buffer_unmap(buffer, &map);
		return;
	}
	if (m_frameCount++ == 0)
		qInfo() << Q_FUNC_INFO << "received first frame" << frameWidth << "x" << frameHeight;
	QImage frame(map.data, frameWidth, frameHeight, frameWidth * 4, QImage::Format_ARGB32);
	{
		QMutexLocker locker(&m_frameMutex);
		m_frameWidth = frameWidth;
		m_frameHeight = frameHeight;
		m_latestFrame = frame.copy();
		m_frameReady = true;
	}
	gst_buffer_unmap(buffer, &map);
}

// Returns the screen rect in the same coordinate space that
// GrabWidget::deviceFrameGeometry() reports widget rects in, so GrabberBase can
// clip and scale widgets consistently. With Qt 6 (non-macOS) widget rects keep
// the screen's logical origin but use physical (DPR-scaled) offsets and sizes;
// with Qt 5 they are plain logical coordinates.
QRect WaylandGrabber::widgetSpaceGeometry(const QScreen *screen)
{
	const QRect logical = screen->geometry();
#if (QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)) && !defined(Q_OS_MACOS)
	const qreal dpr = screen->devicePixelRatio();
	return QRect(logical.topLeft(), QSize(qRound(logical.width() * dpr), qRound(logical.height() * dpr)));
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
	if (std::any_of(grabWidgets.cbegin(), grabWidgets.cend(), [&screenRect](const GrabWidget *widget) {
			return screenRect.intersects(widget->deviceFrameGeometry());
		})) {
			ScreenInfo info;
			info.handle = screen;
			info.rect = screenRect;
			DEBUG_LOW_LEVEL << Q_FUNC_INFO << "logical screen" << screen->geometry()
				<< "widget-space screen" << screenRect
				<< "physical frame" << m_frameWidth << "x" << m_frameHeight;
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
	if (m_pipeline) {
		GstBus *bus = gst_element_get_bus(m_pipeline);
		GstMessage *message = nullptr;
		while ((message = gst_bus_pop_filtered(bus, static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING)))) {
			GError *error = nullptr;
			gchar *debug = nullptr;
			if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
				gst_message_parse_error(message, &error, &debug);
				qWarning() << Q_FUNC_INFO << "GStreamer error:" << (error ? error->message : "unknown") << debug;
			} else {
				gst_message_parse_warning(message, &error, &debug);
				qWarning() << Q_FUNC_INFO << "GStreamer warning:" << (error ? error->message : "unknown") << debug;
			}
			if (error)
				g_error_free(error);
			g_free(debug);
			gst_message_unref(message);
		}
		gst_object_unref(bus);
	}
	QMutexLocker locker(&m_frameMutex);
	if (!m_frameReady || m_latestFrame.isNull())
		return GrabResultFrameNotReady;
	m_grabFrame = m_latestFrame;
	for (GrabbedScreen &screen : _screensWithWidgets) {
		if (screen.screenInfo.rect.width() > 0 && screen.screenInfo.rect.height() > 0) {
			const double scale = static_cast<double>(m_grabFrame.width()) / screen.screenInfo.rect.width();
			if (!qFuzzyCompare(scale, screen.scale))
				qInfo() << Q_FUNC_INFO << "widget-space screen" << screen.screenInfo.rect
					<< "capture scale" << scale << "frame" << m_grabFrame.size();
			screen.scale = scale;
		}
		screen.imgData = m_grabFrame.constBits();
		screen.imgDataSize = static_cast<size_t>(m_grabFrame.sizeInBytes());
		screen.imageWidth = m_grabFrame.width();
		screen.imageHeight = m_grabFrame.height();
		screen.bytesPerRow = m_grabFrame.bytesPerLine();
		screen.imgFormat = BufferFormatArgb;
	}
	return GrabResultOk;
}

#endif

#include "WaylandGrabber.moc"
