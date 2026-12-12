#pragma once

#include "GrabberBase.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include <QDBusUnixFileDescriptor>
#include <QImage>
#include <QMutex>
#include <QSize>

class QScreen;

typedef struct _GstElement GstElement;
typedef struct _GstSample GstSample;

// Captures the screen on Wayland via the xdg-desktop-portal ScreenCast API and
// reads the resulting PipeWire stream with a GStreamer pipeline.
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
	// LED colors are averages over large regions, so frames are downscaled to
	// this width (aspect ratio preserved) and rate-limited inside GStreamer.
	static constexpr int kCaptureWidth = 960;
	static constexpr int kCaptureFps = 30;

	static QRect widgetSpaceGeometry(const QScreen *screen);
	bool startScreenCast();
	void stopScreenCast();
	void storeFrame(GstSample *sample);

	QString m_sessionPath;
	QDBusUnixFileDescriptor m_pipewireFd;
	GstElement *m_pipeline = nullptr;
	QSize m_captureSize; // fixed while the pipeline exists

	QMutex m_frameMutex;
	QImage m_latestFrame; // written by the GStreamer thread, guarded by m_frameMutex
	QImage m_grabFrame;   // keeps the pixels alive while GrabberBase reads them
};

#endif
