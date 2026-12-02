#include "clipboard.h"

#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "settings/streamingpreferences.h"

#include "SDL_compat.h"

#include <QMetaObject>

ClipboardWorker::ClipboardWorker(QObject *parent) :
    QObject(parent)
{
}

void
ClipboardWorker::pushToHost(const QString &text, const ClipboardHostInfo &host)
{
    NvHTTP http(host.address, host.httpsPort, host.serverCert, host.useTrueUid);

    if (http.setClipboardText(text)) {
        emit pushSucceeded(text);
    }
    else {
        emit pushFailed();
    }
}

void
ClipboardWorker::pullFromHost(const ClipboardHostInfo &host)
{
    NvHTTP http(host.address, host.httpsPort, host.serverCert, host.useTrueUid);

    QString text;
    if (http.getClipboardText(text)) {
        emit hostClipboardReceived(text);
    }
}

ClipboardSync::ClipboardSync(NvComputer *computer, StreamingPreferences *preferences, QObject *parent) :
    QObject(parent),
    m_Computer(computer),
    m_Preferences(preferences),
    m_WorkerThread(new QThread(this)),
    m_Worker(new ClipboardWorker()),
    m_PushInFlight(false)
{
    // The host details are passed to the worker with a queued call
    qRegisterMetaType<ClipboardHostInfo>("ClipboardHostInfo");

    m_Worker->moveToThread(m_WorkerThread);

    connect(m_WorkerThread, &QThread::finished, m_Worker, &QObject::deleteLater);

    connect(m_Worker, &ClipboardWorker::hostClipboardReceived,
            this, &ClipboardSync::applyHostClipboard);
    connect(m_Worker, &ClipboardWorker::pushSucceeded,
            this, &ClipboardSync::handlePushSucceeded);
    connect(m_Worker, &ClipboardWorker::pushFailed,
            this, &ClipboardSync::handlePushFailed);

    m_WorkerThread->start();
}

ClipboardSync::~ClipboardSync()
{
    // Stop the worker and wait for it, so that no request can outlive the
    // object that owns the clipboard state.
    m_WorkerThread->quit();
    m_WorkerThread->wait();
}

bool
ClipboardSync::canPushToHost() const
{
    if (m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_OFF) {
        return false;
    }

    // NVIDIA GeForce Experience does not implement the clipboard endpoints
    if (m_Computer->isNvidiaServerSoftware) {
        return false;
    }

    return m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_SEND ||
           m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_BOTH;
}

bool
ClipboardSync::canPullFromHost() const
{
    if (m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_OFF) {
        return false;
    }

    if (m_Computer->isNvidiaServerSoftware) {
        return false;
    }

    return m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_RECEIVE ||
           m_Preferences->clipboardSyncMode == StreamingPreferences::CSM_BOTH;
}

ClipboardHostInfo
ClipboardSync::currentHostInfo() const
{
    ClipboardHostInfo info;
    info.address = m_Computer->activeAddress;
    info.httpsPort = m_Computer->activeHttpsPort;
    info.serverCert = m_Computer->serverCert;
    info.useTrueUid = !m_Computer->isNvidiaServerSoftware;
    return info;
}

void
ClipboardSync::pushToHost()
{
    if (!canPushToHost() || m_PushInFlight) {
        return;
    }

    if (!SDL_HasClipboardText()) {
        return;
    }

    char *text = SDL_GetClipboardText();
    if (text == nullptr) {
        return;
    }

    QString localText = QString::fromUtf8(text);
    SDL_free(text);

    if (localText.isEmpty()) {
        return;
    }

    // Don't send back what the host just sent us
    if (localText == m_LastPulledText) {
        return;
    }

    // The host already has this text
    if (localText == m_LastPushedText) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Sending local clipboard to the host (%d characters)",
                static_cast<int>(localText.length()));

    m_PushInFlight = true;

    QMetaObject::invokeMethod(m_Worker, "pushToHost", Qt::QueuedConnection,
                               Q_ARG(QString, localText),
                               Q_ARG(ClipboardHostInfo, currentHostInfo()));
}

void
ClipboardSync::pullFromHost()
{
    if (!canPullFromHost()) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Requesting the host clipboard");

    QMetaObject::invokeMethod(m_Worker, "pullFromHost", Qt::QueuedConnection,
                               Q_ARG(ClipboardHostInfo, currentHostInfo()));
}

void
ClipboardSync::applyHostClipboard(const QString &text)
{
    if (text.isEmpty()) {
        // Never clear the local clipboard because the host had nothing to share
        return;
    }

    m_LastPulledText = text;

    // This is what we sent to the host, so there is nothing to apply
    if (text == m_LastPushedText) {
        return;
    }

    if (!SDL_HasClipboardText()) {
        return;
    }

    char *current = SDL_GetClipboardText();
    if (current == nullptr) {
        return;
    }

    QString currentText = QString::fromUtf8(current);
    SDL_free(current);

    if (currentText == text) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Applying the host clipboard to the local clipboard (%d characters)",
                static_cast<int>(text.length()));

    if (SDL_SetClipboardText(text.toUtf8().constData()) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Failed to set the local clipboard");
        return;
    }

    emit hostClipboardApplied(text);
}

void
ClipboardSync::handlePushSucceeded(const QString &text)
{
    m_PushInFlight = false;
    m_LastPushedText = text;
}

void
ClipboardSync::handlePushFailed()
{
    m_PushInFlight = false;
}
