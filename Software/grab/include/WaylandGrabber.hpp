#pragma once

#include "GrabberBase.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include <QMutex>
#include <QImage>
#include <QList>
#include <QRect>

class QScreen;

typedef struct _GstElement GstElement;
typedef struct _GstSample GstSample;

struct pw_context;
struct pw_core;
struct pw_stream;
struct pw_thread_loop;

class WaylandGrabber : public GrabberBase
{
	Q_OBJECT
public:
	WaylandGrabber(QObject *parent, GrabberContext *context);
	~WaylandGrabber();

	DECLARE_GRABBER_NAME("WaylandGrabber")

protected:
	void startGrabbing() override;
	void stopGrabbing() override;
	GrabResult grabScreens() override;
	bool reallocate(const QList<ScreenInfo> &screens) override;
	QList<ScreenInfo> *screensWithWidgets(QList<ScreenInfo> *result, const QList<GrabWidget *> &grabWidgets) override;

private:
	// Frames are downscaled to this width (aspect ratio preserved) and
	// rate-limited in the GStreamer pipeline to keep CPU/memory load low.
	static constexpr int kCaptureWidth = 960;
	static constexpr int kCaptureFps = 30;

	static QRect widgetSpaceGeometry(const QScreen *screen);
	bool startScreenCast();
	void stopScreenCast();
	static int onGStreamerFrame(GstElement *sink, WaylandGrabber *grabber);
	void processGStreamerFrame(GstSample *sample);

	GstElement *m_pipeline = nullptr;
	GstElement *m_sink = nullptr;
	uint32_t m_nodeId = 0;
	int m_frameWidth = 0;
	int m_frameHeight = 0;
	uint m_frameCount = 0;
	QMutex m_frameMutex;
	QImage m_latestFrame;
	QImage m_grabFrame;
	bool m_frameReady = false;
};

#endif