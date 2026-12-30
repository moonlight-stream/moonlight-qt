#include "richpresencemanager.h"
#include "utils.h"

#include <QtNetwork/qtnetworkglobal.h>

#if QT_CONFIG(localserver)

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLocalSocket>
#include <QMetaObject>
#include <QObject>
#include <QRandomGenerator>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QtEndian>

#include <cstring>

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#else
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <sys/stat.h>
#include <unistd.h>
#ifdef Q_OS_LINUX
#include <sys/socket.h>
#endif
#endif

static const char* k_ApplicationId = "594668102021677159";
static constexpr int k_RpcVersion = 1;
static constexpr int k_MaxPipeCount = 10;

// Match discord-rpc's 64 KiB maximum IPC frame size (8-byte header + payload)
static constexpr int k_FrameHeaderSize = 8;
static constexpr quint32 k_MaxFrameSize = 64 * 1024;
static constexpr quint32 k_MaxFramePayloadSize = k_MaxFrameSize - k_FrameHeaderSize;
static constexpr qint64 k_MaxWriteBufferSize = 64 * 1024;

// Exponential backoff bounds (matching discord-rpc's Backoff(500, 60 * 1000))
static constexpr qint64 k_MinReconnectDelayMs = 500;
static constexpr qint64 k_MaxReconnectDelayMs = 60 * 1000;
static constexpr qint64 k_MinStableConnectionMs = 5 * 1000;

// Defense against stalled / slowloris / flooding local peers
static constexpr int k_ConnectHandshakeTimeoutMs = 5000;
static constexpr int k_PartialFrameTimeoutMs = 5000;
static constexpr int k_ShutdownFlushTimeoutMs = 100;
static constexpr int k_MaxFramesPerRead = 16;
static constexpr int k_MaxInboundFramesPerSecond = 30;
static constexpr int k_MaxJsonNestingDepth = 32;
static constexpr int k_MaxLogStringLength = 256;
static constexpr int k_MaxActivityStateLength = 128;
#ifdef Q_OS_WIN32
static constexpr DWORD k_PipeBusyWaitMs = 50;
#endif

enum DiscordOpcode : quint32
{
    DiscordOpcodeHandshake = 0,
    DiscordOpcodeFrame = 1,
    DiscordOpcodeClose = 2,
    DiscordOpcodePing = 3,
    DiscordOpcodePong = 4,
};

static QString sanitizeLogString(const QString& input)
{
    QString sanitized;
    int limit = qMin(input.size(), k_MaxLogStringLength);
    sanitized.reserve(limit);
    for (int i = 0; i < limit; ++i) {
        QChar ch = input.at(i);
        if (ch.category() == QChar::Other_Control) {
            continue;
        }
        sanitized.append(ch);
    }
    return sanitized;
}

static bool parseBoundedJsonObject(const QByteArray& payload, QJsonObject& objectOut)
{
    if (payload.isEmpty() || (qint64)payload.size() > (qint64)k_MaxFramePayloadSize) {
        return false;
    }

    // Bound nesting depth before invoking QJsonDocument::fromJson(), whose
    // recursive parser allows up to 1024 levels and can overflow smaller
    // secondary-thread stacks.
    bool inString = false;
    bool escaped = false;
    int depth = 0;
    for (char c : payload) {
        if (inString) {
            if (escaped) {
                escaped = false;
            }
            else if (c == '\\') {
                escaped = true;
            }
            else if (c == '"') {
                inString = false;
            }
        }
        else {
            if (c == '"') {
                inString = true;
            }
            else if (c == '{' || c == '[') {
                if (++depth > k_MaxJsonNestingDepth) {
                    return false;
                }
            }
            else if (c == '}' || c == ']') {
                if (depth == 0) {
                    return false;
                }
                depth--;
            }
        }
    }

    if (inString || depth != 0) {
        return false;
    }

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    objectOut = doc.object();
    return true;
}

#ifdef Q_OS_WIN32
static bool isTrustedPipeOwner(HANDLE pipe)
{
    // Verify the connected pipe server instance runs in our interactive session
    // (works across UAC elevation boundaries and prevents cross-session access).
    ULONG serverSessionId = 0;
    DWORD currentSessionId = 0;
    if (!GetNamedPipeServerSessionId(pipe, &serverSessionId) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &currentSessionId) ||
        serverSessionId != currentSessionId) {
        return false;
    }

    PSID pipeOwnerSid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                        &pipeOwnerSid, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) {
        return false;
    }

    bool trusted = false;
    if (pipeOwnerSid != nullptr) {
        // Allow our own user SID, or Builtin Administrators when Discord is run elevated
        if (IsWellKnownSid(pipeOwnerSid, WinBuiltinAdministratorsSid)) {
            trusted = true;
        }
        else {
            HANDLE token = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
                alignas(TOKEN_USER) BYTE tokenBuf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
                DWORD tokenLen = 0;
                if (GetTokenInformation(token, TokenUser, tokenBuf, sizeof(tokenBuf), &tokenLen)) {
                    const TOKEN_USER* tokenUser = (const TOKEN_USER*)tokenBuf;
                    trusted = EqualSid(pipeOwnerSid, tokenUser->User.Sid) != FALSE;
                }
                CloseHandle(token);
            }
        }
    }

    LocalFree(sd);
    return trusted;
}

static HANDLE openTrustedNamedPipe(const QString& pipeName)
{
    QString fullPath = "\\\\.\\pipe\\" + pipeName;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 2; ++attempt) {
        pipe = CreateFileW((LPCWSTR)fullPath.utf16(),
                           GENERIC_READ | GENERIC_WRITE,
                           0,
                           nullptr,
                           OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS,
                           nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        if (attempt == 0 && GetLastError() == ERROR_PIPE_BUSY &&
            WaitNamedPipeW((LPCWSTR)fullPath.utf16(), k_PipeBusyWaitMs)) {
            continue;
        }
        return INVALID_HANDLE_VALUE;
    }

    if (pipe == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    if (GetFileType(pipe) != FILE_TYPE_PIPE || !isTrustedPipeOwner(pipe)) {
        CloseHandle(pipe);
        return INVALID_HANDLE_VALUE;
    }

    return pipe;
}
#else
static bool isTrustedPrivateDirectory(const QString& dirPath,
                                      uid_t expectedUid,
                                      QString& canonicalPathOut)
{
    if (dirPath.isEmpty()) {
        return false;
    }

    QString cleanedPath = QDir::cleanPath(dirPath);
    if (!QDir::isAbsolutePath(cleanedPath)) {
        return false;
    }

    QByteArray rawEncoded = QFile::encodeName(cleanedPath);
    struct stat rawSt = {};
    if (rawEncoded.isEmpty() || lstat(rawEncoded.constData(), &rawSt) != 0 || !S_ISDIR(rawSt.st_mode)) {
        return false;
    }

    QString canonicalPath = QFileInfo(cleanedPath).canonicalFilePath();
    if (canonicalPath.isEmpty()) {
        return false;
    }

    QByteArray canonicalEncoded = QFile::encodeName(canonicalPath);
    struct stat dirSt = {};
    if (canonicalEncoded.isEmpty() || lstat(canonicalEncoded.constData(), &dirSt) != 0 || !S_ISDIR(dirSt.st_mode)) {
        return false;
    }

    // Directory must be owned by the current user with strict 0700 permissions
    // (no group/other access), rejecting /tmp and any shared directory.
    if (dirSt.st_uid != expectedUid ||
        (dirSt.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO)) != S_IRWXU) {
        return false;
    }

    // Ensure no ancestor directory up to root is writable by group or others,
    // and every ancestor is owned by root or the current user.
    QDir parentDir(canonicalPath);
    while (parentDir.cdUp()) {
        QByteArray ancestorEncoded = QFile::encodeName(parentDir.path());
        struct stat ancestorSt = {};
        if (ancestorEncoded.isEmpty() || lstat(ancestorEncoded.constData(), &ancestorSt) != 0 || !S_ISDIR(ancestorSt.st_mode)) {
            return false;
        }
        if (ancestorSt.st_uid != 0 && ancestorSt.st_uid != expectedUid) {
            return false;
        }
        if ((ancestorSt.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            return false;
        }
        if (parentDir.isRoot()) {
            break;
        }
    }

    canonicalPathOut = canonicalPath;
    return true;
}

static bool isValidUserOwnedUnixSocket(const QString& socketPath, uid_t expectedUid)
{
    QByteArray encodedPath = QFile::encodeName(socketPath);
    if (encodedPath.isEmpty()) {
        return false;
    }

    struct stat st = {};
    if (lstat(encodedPath.constData(), &st) != 0) {
        return false;
    }

    return S_ISSOCK(st.st_mode) && st.st_uid == expectedUid;
}

static bool isUnixPeerOwnedByCurrentUser(qintptr fd)
{
    if (fd < 0) {
        return false;
    }

#if defined(Q_OS_LINUX)
    struct ucred cred = {};
    socklen_t len = sizeof(cred);
    return getsockopt((int)fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
           len == sizeof(cred) &&
           cred.uid == geteuid();
#elif defined(Q_OS_DARWIN) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
    uid_t peerUid = (uid_t)-1;
    gid_t peerGid = (gid_t)-1;
    return getpeereid((int)fd, &peerUid, &peerGid) == 0 &&
           peerUid == geteuid();
#else
    qWarning() << "Unable to verify Discord IPC peer credentials on this platform";
    return false;
#endif
}
#endif // Q_OS_WIN32

class DiscordIpcWorker : public QObject
{
    Q_OBJECT

public:
    DiscordIpcWorker(QString gameName, qint64 startTimestamp)
        : m_GameName(gameName),
          m_StartTimestamp(startTimestamp),
          m_Pid(QCoreApplication::applicationPid())
    {
    }

public slots:
    void start()
    {
        if (m_Stopping) {
            return;
        }

        m_ReconnectTimer = new QTimer(this);
        m_ReconnectTimer->setSingleShot(true);
        connect(m_ReconnectTimer, &QTimer::timeout, this, &DiscordIpcWorker::beginConnectScan);

        m_TimeoutTimer = new QTimer(this);
        m_TimeoutTimer->setSingleShot(true);
        connect(m_TimeoutTimer, &QTimer::timeout, this, &DiscordIpcWorker::onTimeout);

        beginConnectScan();
    }

    void stop()
    {
        if (m_Stopping) {
            return;
        }
        m_Stopping = true;

        if (m_ReconnectTimer != nullptr) {
            m_ReconnectTimer->stop();
        }
        if (m_TimeoutTimer != nullptr) {
            m_TimeoutTimer->stop();
        }

        m_PendingActivityNonce.clear();

        if (m_Socket != nullptr) {
            m_Socket->disconnect(this);

            if (m_State == State::Connected &&
                m_Socket->state() == QLocalSocket::ConnectedState &&
                m_Socket->bytesToWrite() == 0) {
                if (sendSetActivity(false)) {
                    m_Socket->flush();
                    if (m_Socket->bytesToWrite() > 0) {
                        m_Socket->waitForBytesWritten(k_ShutdownFlushTimeoutMs);
                    }
                }
            }

            m_State = State::Disconnected;
            if (m_Socket->bytesToWrite() == 0 &&
                m_Socket->state() == QLocalSocket::ConnectedState) {
                m_Socket->close();
            }
            else {
                m_Socket->abort();
            }

            m_Socket->deleteLater();
            m_Socket = nullptr;
        }

        QThread::currentThread()->quit();
    }

private slots:
    void beginConnectScan()
    {
        if (m_Stopping || m_State != State::Disconnected) {
            return;
        }

        m_CandidateEndpoints = discoverEndpoints();
        m_NextCandidateIndex = 0;
        tryNextEndpoint();
    }

    void tryNextEndpoint()
    {
        if (m_Stopping || m_State != State::Disconnected) {
            return;
        }

        destroySocket();

        while (m_NextCandidateIndex < m_CandidateEndpoints.size()) {
            QString endpoint = m_CandidateEndpoints.at(m_NextCandidateIndex++);

#ifdef Q_OS_WIN32
            HANDLE pipe = openTrustedNamedPipe(endpoint);
            if (pipe == INVALID_HANDLE_VALUE) {
                continue;
            }

            QLocalSocket* socket = createSocket();
            m_State = State::Connecting;
            if (!socket->setSocketDescriptor((qintptr)pipe,
                                             QLocalSocket::ConnectedState,
                                             QIODevice::ReadWrite)) {
                CloseHandle(pipe);
                m_State = State::Disconnected;
                destroySocket();
                continue;
            }

            if (m_State != State::Connecting) {
                return;
            }

            onConnected();
            return;
#else
            if (!isValidUserOwnedUnixSocket(endpoint, geteuid())) {
                continue;
            }

            QLocalSocket* socket = createSocket();
            m_State = State::Connecting;
            m_TimeoutTimer->start(k_ConnectHandshakeTimeoutMs);
            socket->connectToServer(endpoint, QIODevice::ReadWrite);
            return;
#endif
        }

        scheduleReconnect();
    }

    void onConnected()
    {
        if (m_Stopping || m_State != State::Connecting || m_Socket == nullptr) {
            return;
        }

#ifndef Q_OS_WIN32
        if (!isUnixPeerOwnedByCurrentUser(m_Socket->socketDescriptor())) {
            handleConnectionClosed("Peer UID mismatch");
            return;
        }
#endif

        m_RateWindowTimer.start();
        m_FramesInWindow = 0;

        QJsonObject handshake;
        handshake["v"] = k_RpcVersion;
        handshake["client_id"] = k_ApplicationId;

        QByteArray payload = QJsonDocument(handshake).toJson(QJsonDocument::Compact);

        m_State = State::SentHandshake;
        m_TimeoutTimer->start(k_ConnectHandshakeTimeoutMs);

        if (!sendFrame(DiscordOpcodeHandshake, payload)) {
            handleConnectionClosed("Failed to send handshake");
            return;
        }

        if (!m_Stopping && m_Socket != nullptr && m_Socket->bytesAvailable() > 0) {
            onReadyRead();
        }
    }

    void onReadyRead()
    {
        if (m_Stopping || m_Socket == nullptr ||
            (m_State != State::SentHandshake && m_State != State::Connected)) {
            return;
        }

        int framesProcessed = 0;
        while (framesProcessed < k_MaxFramesPerRead) {
            qint64 available = m_Socket->bytesAvailable();
            if (available < k_FrameHeaderSize) {
                if (available > 0 && m_State == State::Connected && !m_TimeoutTimer->isActive()) {
                    m_TimeoutTimer->start(k_PartialFrameTimeoutMs);
                }
                break;
            }

            uchar header[k_FrameHeaderSize];
            if (m_Socket->peek((char*)header, k_FrameHeaderSize) != k_FrameHeaderSize) {
                break;
            }

            quint32 rawOpcode = qFromLittleEndian<quint32>(header);
            quint32 payloadLength = qFromLittleEndian<quint32>(header + sizeof(quint32));

            if (payloadLength > k_MaxFramePayloadSize) {
                handleConnectionClosed("Frame payload exceeds maximum size");
                return;
            }

            qint64 totalFrameSize = (qint64)k_FrameHeaderSize + (qint64)payloadLength;
            if (available < totalFrameSize) {
                if (m_State == State::Connected && !m_TimeoutTimer->isActive()) {
                    m_TimeoutTimer->start(k_PartialFrameTimeoutMs);
                }
                break;
            }

            QByteArray frame = m_Socket->read(totalFrameSize);
            if (frame.size() != totalFrameSize) {
                handleConnectionClosed("Short read on IPC frame");
                return;
            }

            if (m_State == State::Connected) {
                m_TimeoutTimer->stop();
            }

            if (m_RateWindowTimer.elapsed() >= 1000) {
                m_RateWindowTimer.restart();
                m_FramesInWindow = 0;
            }
            if (++m_FramesInWindow > k_MaxInboundFramesPerSecond) {
                handleConnectionClosed("Peer exceeded frame rate limit");
                return;
            }

            QByteArray payload = QByteArray::fromRawData(frame.constData() + k_FrameHeaderSize, (int)payloadLength);
            if (!processFrame(rawOpcode, payload)) {
                return;
            }

            framesProcessed++;
        }

        if (!m_Stopping && m_Socket != nullptr &&
            framesProcessed >= k_MaxFramesPerRead &&
            (m_State == State::SentHandshake || m_State == State::Connected) &&
            m_Socket->bytesAvailable() > 0) {
            QTimer::singleShot(0, this, &DiscordIpcWorker::onReadyRead);
        }
    }

    void onDisconnected()
    {
        if (m_Stopping || m_State == State::Disconnected) {
            return;
        }

        handleConnectionClosed("Pipe closed");
    }

    void onError(QLocalSocket::LocalSocketError socketError)
    {
        if (m_Stopping || m_State == State::Disconnected) {
            return;
        }

        if (m_State == State::Connecting) {
            handleConnectionClosed(QString());
            return;
        }

        QString message = (socketError == QLocalSocket::PeerClosedError || m_Socket == nullptr)
                              ? QString("Pipe closed")
                              : sanitizeLogString(m_Socket->errorString());
        handleConnectionClosed(message);
    }

    void onTimeout()
    {
        if (m_Stopping || m_State == State::Disconnected) {
            return;
        }

        if (m_State == State::Connecting) {
            handleConnectionClosed(QString());
        }
        else if (m_State == State::SentHandshake) {
            handleConnectionClosed("Handshake timed out");
        }
        else {
            handleConnectionClosed("Partial data in frame");
        }
    }

private:
    enum class State
    {
        Disconnected,
        Connecting,
        SentHandshake,
        Connected,
    };

    QLocalSocket* createSocket()
    {
        destroySocket();

        m_Socket = new QLocalSocket(this);
        m_Socket->setReadBufferSize(k_MaxFrameSize);

        connect(m_Socket, &QLocalSocket::connected, this, &DiscordIpcWorker::onConnected);
        connect(m_Socket, &QLocalSocket::readyRead, this, &DiscordIpcWorker::onReadyRead);
        connect(m_Socket, &QLocalSocket::disconnected, this, &DiscordIpcWorker::onDisconnected);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
        connect(m_Socket, &QLocalSocket::errorOccurred, this, &DiscordIpcWorker::onError);
#else
        connect(m_Socket,
                QOverload<QLocalSocket::LocalSocketError>::of(&QLocalSocket::error),
                this,
                &DiscordIpcWorker::onError);
#endif

        return m_Socket;
    }

    void destroySocket()
    {
        if (m_Socket != nullptr) {
            m_Socket->disconnect(this);
            m_Socket->abort();
            m_Socket->deleteLater();
            m_Socket = nullptr;
        }
    }

    QStringList discoverEndpoints()
    {
        QStringList endpoints;

#ifdef Q_OS_WIN32
        endpoints.reserve(k_MaxPipeCount);
        for (int i = 0; i < k_MaxPipeCount; ++i) {
            endpoints.append(QString("discord-ipc-%1").arg(i));
        }
#else
        uid_t expectedUid = geteuid();

#ifdef Q_OS_DARWIN
        QString baseDir = qEnvironmentVariable("TMPDIR");
        if (baseDir.isEmpty()) {
            baseDir = QDir::tempPath();
        }
#else
        QString baseDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
#endif

        QString canonicalBase;
        if (!isTrustedPrivateDirectory(baseDir, expectedUid, canonicalBase)) {
            return endpoints;
        }

        QStringList searchDirs { canonicalBase };
#ifndef Q_OS_DARWIN
        // Also check Flatpak and Snap Discord IPC subdirectories inside the 0700 runtime dir
        searchDirs.append(canonicalBase + "/app/com.discordapp.Discord");
        searchDirs.append(canonicalBase + "/snap.discord");
#endif

        for (const QString& dir : searchDirs) {
            if (!QDir(dir).exists()) {
                continue;
            }
            for (int i = 0; i < k_MaxPipeCount; ++i) {
                QString socketPath = dir + QString("/discord-ipc-%1").arg(i);
                if (isValidUserOwnedUnixSocket(socketPath, expectedUid)) {
                    endpoints.append(socketPath);
                }
            }
        }
#endif

        return endpoints;
    }

    bool processFrame(quint32 rawOpcode, const QByteArray& payload)
    {
        switch (rawOpcode) {
        case DiscordOpcodeClose: {
            QString message = "Pipe closed";
            QJsonObject obj;
            if (!payload.isEmpty() && parseBoundedJsonObject(payload, obj)) {
                int code = obj.value("code").toInt(0);
                QString closeMsg = sanitizeLogString(obj.value("message").toString());
                if (code != 0 && !closeMsg.isEmpty()) {
                    message = QString("Close (%1): %2").arg(code).arg(closeMsg);
                }
                else if (code != 0) {
                    message = QString("Close (%1)").arg(code);
                }
                else if (!closeMsg.isEmpty()) {
                    message = closeMsg;
                }
            }
            handleConnectionClosed(message);
            return false;
        }

        case DiscordOpcodePing: {
            if (m_State != State::Connected) {
                handleConnectionClosed("Unexpected ping before handshake");
                return false;
            }
            if (!sendFrame(DiscordOpcodePong, payload)) {
                handleConnectionClosed("Failed to send pong");
                return false;
            }
            return true;
        }

        case DiscordOpcodePong: {
            if (m_State != State::Connected) {
                handleConnectionClosed("Unexpected pong before handshake");
                return false;
            }
            return true;
        }

        case DiscordOpcodeFrame: {
            QJsonObject obj;
            if (!parseBoundedJsonObject(payload, obj)) {
                handleConnectionClosed("Invalid JSON in IPC frame");
                return false;
            }

            if (m_State == State::SentHandshake) {
                if (obj["cmd"].toString() == "DISPATCH" && obj["evt"].toString() == "READY") {
                    m_State = State::Connected;
                    m_TimeoutTimer->stop();
                    m_ConnectedTimer.start();

                    QJsonObject data = obj["data"].toObject();
                    QJsonObject user = data["user"].toObject();
                    QString username = sanitizeLogString(user["username"].toString());
                    qInfo() << "Discord integration ready for user:" << username;

                    if (!sendSetActivity(true)) {
                        handleConnectionClosed("Failed to send activity");
                        return false;
                    }
                    return true;
                }
                else {
                    handleConnectionClosed("Unexpected handshake response");
                    return false;
                }
            }
            else {
                QJsonValue nonceVal = obj["nonce"];
                if (!m_PendingActivityNonce.isEmpty() &&
                    nonceVal.isString() &&
                    nonceVal.toString() == m_PendingActivityNonce) {
                    m_PendingActivityNonce.clear();
                    if (obj["evt"].toString() == "ERROR") {
                        QJsonObject data = obj["data"].toObject();
                        int code = data.value("code").toInt(0);
                        QString message = sanitizeLogString(data["message"].toString());
                        qWarning() << "Discord integration error:" << code << message;
                    }
                }
                return true;
            }
        }

        case DiscordOpcodeHandshake:
        default:
            handleConnectionClosed("Bad IPC frame");
            return false;
        }
    }

    bool sendFrame(DiscordOpcode opcode, const QByteArray& payload)
    {
        if (m_Socket == nullptr || m_Socket->state() != QLocalSocket::ConnectedState) {
            return false;
        }

        if (payload.size() < 0 || (qint64)payload.size() > (qint64)k_MaxFramePayloadSize) {
            return false;
        }

        qint64 totalSize = (qint64)k_FrameHeaderSize + payload.size();
        if (m_Socket->bytesToWrite() + totalSize > k_MaxWriteBufferSize) {
            return false;
        }

        QByteArray frame;
        frame.resize((int)totalSize);
        uchar* ptr = (uchar*)frame.data();
        qToLittleEndian<quint32>(opcode, ptr);
        qToLittleEndian<quint32>((quint32)payload.size(), ptr + sizeof(quint32));
        if (!payload.isEmpty()) {
            memcpy(ptr + k_FrameHeaderSize, payload.constData(), (size_t)payload.size());
        }

        return m_Socket->write(frame) == frame.size();
    }

    bool sendSetActivity(bool active)
    {
        QJsonObject args;
        args["pid"] = m_Pid;

        if (active) {
            QJsonObject timestamps;
            timestamps["start"] = m_StartTimestamp;

            QJsonObject assets;
            assets["large_image"] = "icon";

            QString state = QString("Streaming ") + m_GameName;
            if (state.size() > k_MaxActivityStateLength) {
                int truncatedLength = k_MaxActivityStateLength;
                if (state.at(truncatedLength - 1).isHighSurrogate()) {
                    truncatedLength--;
                }
                state.truncate(truncatedLength);
            }

            QJsonObject activity;
            activity["state"] = state;
            activity["timestamps"] = timestamps;
            activity["assets"] = assets;
            activity["instance"] = false;

            args["activity"] = activity;
        }

        QString nonce = QString::number(m_Nonce++);

        QJsonObject root;
        root["nonce"] = nonce;
        root["cmd"] = "SET_ACTIVITY";
        root["args"] = args;

        QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Compact);
        if (!sendFrame(DiscordOpcodeFrame, payload)) {
            return false;
        }

        if (active) {
            m_PendingActivityNonce = nonce;
        }
        return true;
    }

    void handleConnectionClosed(const QString& message)
    {
        State oldState = m_State;
        m_State = State::Disconnected;
        m_PendingActivityNonce.clear();

        if (m_TimeoutTimer != nullptr) {
            m_TimeoutTimer->stop();
        }

        destroySocket();

        if (m_Stopping) {
            return;
        }

        if (oldState == State::Connected || oldState == State::SentHandshake) {
            qInfo() << "Discord integration disconnected:" << message;
        }

        if (oldState == State::Connecting || oldState == State::SentHandshake) {
            // Advance through remaining candidate pipes so a dead or squatted pipe
            // cannot prevent connecting to the real Discord instance on another index.
            if (m_NextCandidateIndex < m_CandidateEndpoints.size()) {
                QTimer::singleShot(0, this, &DiscordIpcWorker::tryNextEndpoint);
            }
            else {
                scheduleReconnect();
            }
        }
        else if (oldState == State::Connected) {
            // Only reset backoff if the connection remained healthy for a minimum duration,
            // preventing rapid reconnect loops against a hostile peer that drops right after READY.
            if (m_ConnectedTimer.isValid() && m_ConnectedTimer.elapsed() >= k_MinStableConnectionMs) {
                m_BackoffMs = k_MinReconnectDelayMs;
            }
            m_ConnectedTimer.invalidate();
            scheduleReconnect();
        }
    }

    void scheduleReconnect()
    {
        if (m_Stopping || m_ReconnectTimer == nullptr) {
            return;
        }

        double rand01 = QRandomGenerator::global()->generateDouble();
        qint64 delay = (qint64)((double)m_BackoffMs * 2.0 * rand01);
        m_BackoffMs = qMin(m_BackoffMs + delay, k_MaxReconnectDelayMs);

        m_ReconnectTimer->start((int)m_BackoffMs);
    }

    QString m_GameName;
    qint64 m_StartTimestamp;
    qint64 m_Pid;

    QLocalSocket* m_Socket = nullptr;
    QTimer* m_ReconnectTimer = nullptr;
    QTimer* m_TimeoutTimer = nullptr;

    State m_State = State::Disconnected;
    QStringList m_CandidateEndpoints;
    int m_NextCandidateIndex = 0;
    qint64 m_BackoffMs = k_MinReconnectDelayMs;
    quint64 m_Nonce = 1;
    QString m_PendingActivityNonce;

    QElapsedTimer m_RateWindowTimer;
    QElapsedTimer m_ConnectedTimer;
    int m_FramesInWindow = 0;
    bool m_Stopping = false;
};

RichPresenceManager::RichPresenceManager(StreamingPreferences& prefs, QString gameName)
    : m_Thread(nullptr),
      m_Worker(nullptr)
{
    if (prefs.richPresence && WMUtils::isRunningDesktopEnvironment()) {
        m_Thread = new QThread();
        m_Thread->setObjectName("Discord Rich Presence");
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        m_Thread->setServiceLevel(QThread::QualityOfService::Eco);
#endif

        m_Worker = new DiscordIpcWorker(gameName, QDateTime::currentSecsSinceEpoch());
        m_Worker->moveToThread(m_Thread);

        QObject::connect(m_Thread, &QThread::started, m_Worker, &DiscordIpcWorker::start);
        QObject::connect(m_Thread, &QThread::finished, m_Worker, &QObject::deleteLater);
        m_Thread->start(QThread::LowPriority);
    }
}

RichPresenceManager::~RichPresenceManager()
{
    if (m_Thread != nullptr) {
        QMetaObject::invokeMethod(m_Worker, "stop", Qt::QueuedConnection);
        m_Thread->wait();
        delete m_Thread;
    }
}

#include "richpresencemanager.moc"

#else

RichPresenceManager::RichPresenceManager(StreamingPreferences& prefs, QString gameName)
    : m_Thread(nullptr),
      m_Worker(nullptr)
{
    Q_UNUSED(prefs)
    Q_UNUSED(gameName)
}

RichPresenceManager::~RichPresenceManager()
{
}

#endif
