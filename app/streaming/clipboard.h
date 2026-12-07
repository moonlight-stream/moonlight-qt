#pragma once

#include <QObject>
#include <QString>
#include <QThread>

#include <QSslCertificate>

#include "backend/nvaddress.h"

class NvComputer;
class StreamingPreferences;

/**
 * @brief Snapshot of the host connection details needed to reach the host clipboard.
 *
 * The values are captured on the streaming thread and handed to the clipboard
 * worker so that the worker never has to read the NvComputer state, which is
 * owned and updated by the streaming thread.
 */
struct ClipboardHostInfo
{
    NvAddress address;              ///< Address of the host.
    uint16_t httpsPort = 0;         ///< HTTPS port of the host.
    QSslCertificate serverCert;     ///< Server certificate used to validate the host.
    bool useTrueUid = true;         ///< True if the host expects the real unique ID.
};

// The host details travel to the worker thread through a queued call, so the
// type has to be known to the meta-object system.
Q_DECLARE_METATYPE(ClipboardHostInfo)

/**
 * @brief Performs the host clipboard requests on a dedicated thread.
 *
 * The worker creates its own NvHTTP instance, which means the network access
 * manager (and therefore the client certificate) lives in the worker thread and
 * is only ever used from there.
 */
class ClipboardWorker : public QObject
{
    Q_OBJECT

public:
    explicit ClipboardWorker(QObject *parent = nullptr);

public slots:
    /**
     * @brief Send the given text to the host clipboard.
     *
     * @param text Text to place on the host clipboard.
     * @param host Connection details of the host.
     */
    void pushToHost(const QString &text, const ClipboardHostInfo &host);

    /**
     * @brief Fetch the host clipboard contents.
     *
     * @param host Connection details of the host.
     */
    void pullFromHost(const ClipboardHostInfo &host);

signals:
    /**
     * @brief Emitted when the host clipboard was fetched successfully.
     *
     * @param text Text contents of the host clipboard.
     */
    void hostClipboardReceived(const QString &text);

    /**
     * @brief Emitted when the host accepted a clipboard update.
     *
     * @param text Text that the host placed on its clipboard.
     */
    void pushSucceeded(const QString &text);

    /**
     * @brief Emitted when the host refused a clipboard update.
     */
    void pushFailed();
};

/**
 * @brief Keeps the local clipboard and the clipboard of the host in sync.
 *
 * The local clipboard is only touched on the streaming thread, since that is
 * the thread that owns the SDL window. The requests to the host are performed
 * on a worker thread so that the stream never stalls on the network.
 */
class ClipboardSync : public QObject
{
    Q_OBJECT

public:
    ClipboardSync(NvComputer *computer, StreamingPreferences *preferences, QObject *parent = nullptr);
    ~ClipboardSync();

    /**
     * @brief Send the local clipboard contents to the host.
     */
    void pushToHost();

    /**
     * @brief Fetch the host clipboard contents into the local clipboard.
     */
    void pullFromHost();

signals:
    /**
     * @brief Emitted when the local clipboard was replaced by the host clipboard.
     *
     * @param text Text contents that were applied to the local clipboard.
     */
    void hostClipboardApplied(const QString &text);

private slots:
    /**
     * @brief Apply the host clipboard contents to the local clipboard.
     *
     * @param text Text contents of the host clipboard.
     */
    void applyHostClipboard(const QString &text);

    /**
     * @brief Handle the result of a clipboard update sent to the host.
     *
     * @param text Text that was sent to the host.
     */
    void handlePushSucceeded(const QString &text);

    /**
     * @brief Handle a clipboard update that the host refused.
     */
    void handlePushFailed();

private:
    /**
     * @brief Check whether the local clipboard may be sent to the host.
     *
     * @return True if the host should receive the local clipboard.
     */
    bool canPushToHost() const;

    /**
     * @brief Check whether the host clipboard may replace the local clipboard.
     *
     * @return True if the host clipboard may be applied locally.
     */
    bool canPullFromHost() const;

    /**
     * @brief Capture the current host connection details.
     *
     * @return The connection details to use for the next request.
     */
    ClipboardHostInfo currentHostInfo() const;

    NvComputer *m_Computer;
    StreamingPreferences *m_Preferences;
    QThread *m_WorkerThread;
    ClipboardWorker *m_Worker;
    QString m_LastPushedText;
    QString m_LastPulledText;
    bool m_PushInFlight;
};
