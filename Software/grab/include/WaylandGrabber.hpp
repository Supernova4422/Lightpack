#pragma once

#include "GrabberBase.hpp"

#ifdef WAYLAND_GRAB_SUPPORT

#include <QDBusUnixFileDescriptor>
#include <QImage>
#include <QMutex>
#include <QPointer>
#include <QScreen>
#include <QTimer>
#include <QVariant>

typedef struct _GstElement GstElement;
typedef struct _GstSample GstSample;

// Captures the screen on Wayland via the xdg-desktop-portal ScreenCast API and
// reads the resulting PipeWire stream with a GStreamer pipeline.
class WaylandGrabber : public GrabberBase
{
	Q_OBJECT
public:
	WaylandGrabber(QObject *parent, GrabberContext *context);
	~WaylandGrabber() override;

	DECLARE_GRABBER_NAME("WaylandGrabber")

	void startGrabbing() override;
	void stopGrabbing() override;
	bool isGrabbingStarted() const override;

protected:
	GrabResult grabScreens() override;
	bool reallocate(const QList<ScreenInfo> &screens) override;
	QList<ScreenInfo> *screensWithWidgets(QList<ScreenInfo> *result, const QList<GrabWidget *> &grabWidgets) override;

private slots:
	void onPortalResponse(uint code, const QVariantMap &results);
	void onSessionClosed(const QVariantMap &details);

private:
	enum class HandshakeStep {
		Idle,
		CreateSession,
		SelectSources,
		Start,
		OpenPipeWireRemote
	};

	// LED colors are averages over large regions, so frames are downscaled so the
	// longest edge is at most this size (aspect ratio preserved) and rate-limited in GStreamer.
	static constexpr int kCaptureMaxDimension = 960;
	static constexpr int kCaptureFps = 24;

	void startScreenCast();
	void stopScreenCast();
	void callPortalAsync(HandshakeStep step, const QString &method, QVariantList args, QVariantMap options = {});
	void cancelPendingRequest(bool closeRemote);
	bool startPipeline(quint32 nodeId, const QSize &streamSize);
	void storeFrame(GstSample *sample);

	HandshakeStep m_step = HandshakeStep::Idle;
	quint64 m_generation = 0;
	QString m_pendingRequestPath;
	QTimer m_portalTimeout;
	QString m_sessionPath;
	QPointer<QScreen> m_screen;
	QDBusUnixFileDescriptor m_pipewireFd;
	GstElement *m_pipeline = nullptr;

	QMutex m_frameMutex;
	QImage m_latestFrame; // written by the GStreamer thread, guarded by m_frameMutex
	QImage m_grabFrame;   // keeps the pixels alive while GrabberBase reads them
};

#endif
