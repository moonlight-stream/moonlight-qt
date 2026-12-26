#include "nvhttp.h"
#include "nvcomputer.h"
#include <Limelight.h>

#include <QCoreApplication>
#include <QDebug>
#include <QScopedPointer>
#include <QUuid>
#include <QtNetwork/QNetworkReply>
#include <QEventLoop>
#include <QTimer>
#include <QXmlStreamReader>
#include <QImageReader>
#include <QtEndian>
#include <QNetworkProxy>
#include <QTextStream>

#include <stdexcept>
#include <string.h>

#define FAST_FAIL_TIMEOUT_MS 2000
#define REQUEST_TIMEOUT_MS 5000
#define LAUNCH_TIMEOUT_MS 120000
#define RESUME_TIMEOUT_MS 30000
#define QUIT_TIMEOUT_MS 30000

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
#define XML_NAME_EQUALS(x, y) ((x) == (y))
#else
#define XML_NAME_EQUALS(x, y) ((x) == (u##y))
#endif

static void configureXmlReader(QXmlStreamReader& xmlReader)
{
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    // Prevent DTD entity expansion bombs while preserving built-in XML entities
    xmlReader.setEntityExpansionLimit(1);
#else
    Q_UNUSED(xmlReader);
#endif
}

static QString computeSelfSignedSpkiId(const QSslCertificate& cert)
{
    struct ServerIdentityDeleter
    {
        static inline void cleanup(PSERVER_IDENTITY id)
        {
            LiFreeServerIdentity(id);
        }
    };

    if (cert.isNull()) {
        return QString();
    }

    QByteArray certPem = cert.toPem();
    PSERVER_IDENTITY rawId = nullptr;
    int status = LiComputeServerIdentityFromCert(certPem.constData(), nullptr, 0, &rawId);
    QScopedPointer<SERVER_IDENTITY, ServerIdentityDeleter> id(rawId);

    if (status == LI_SID_OK && id && id->serverId != nullptr) {
        return QString::fromUtf8(id->serverId);
    }

    return QString();
}

static bool isSameSelfSignedSpki(const QSslCertificate& expectedCert, const QSslCertificate& peerCert)
{
    QString expectedSpkiId = computeSelfSignedSpkiId(expectedCert);
    if (expectedSpkiId.isEmpty()) {
        return false;
    }

    return computeSelfSignedSpkiId(peerCert) == expectedSpkiId;
}

NvHTTP::NvHTTP(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert, bool useTrueUid, QNetworkAccessManager* nam, bool preferHttps) :
    m_Nam(nam ? nam : new QNetworkAccessManager(this)),
    m_ServerCert(serverCert),
    m_PreferHttps(preferHttps),
    m_UseTrueUid(useTrueUid)
{
    m_BaseUrlHttp.setScheme("http");
    m_BaseUrlHttps.setScheme("https");

    setAddress(address);
    setHttpsPort(httpsPort);

    // Never use a proxy server
    QNetworkProxy noProxy(QNetworkProxy::NoProxy);
    m_Nam->setProxy(noProxy);

    // Never follow HTTP/HTTPS redirects
    m_Nam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
}

NvHTTP::NvHTTP(NvComputer* computer, QNetworkAccessManager* nam) :
    m_Nam(nam ? nam : new QNetworkAccessManager(this))
{
    m_BaseUrlHttp.setScheme("http");
    m_BaseUrlHttps.setScheme("https");

    NvAddress activeAddress;
    uint16_t activeHttpsPort;
    {
        QReadLocker lock(&computer->lock);
        activeAddress = computer->activeAddress;
        activeHttpsPort = computer->activeHttpsPort;
        m_ServerCert = computer->serverCert;
        m_PreferHttps = computer->isCaTrustedIdentity();
        m_UseTrueUid = !computer->isNvidiaServerSoftware;
    }

    setAddress(activeAddress);
    setHttpsPort(activeHttpsPort);

    // Never use a proxy server
    QNetworkProxy noProxy(QNetworkProxy::NoProxy);
    m_Nam->setProxy(noProxy);

    // Never follow HTTP/HTTPS redirects
    m_Nam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
}

void NvHTTP::setServerCert(QSslCertificate serverCert)
{
    m_ServerCert = serverCert;
}

void NvHTTP::setPreferHttps(bool preferHttps)
{
    m_PreferHttps = preferHttps;
}

void NvHTTP::setAddress(NvAddress address)
{
    Q_ASSERT(!address.isNull());

    m_Address = address;

    m_BaseUrlHttp.setHost(address.address());
    m_BaseUrlHttps.setHost(address.address());

    m_BaseUrlHttp.setPort(address.port());
}

void NvHTTP::setHttpsPort(uint16_t port)
{
    m_BaseUrlHttps.setPort(port);
}

void NvHTTP::setTrueUid(bool useTrueUid)
{
    m_UseTrueUid = useTrueUid;
}

NvAddress NvHTTP::address()
{
    return m_Address;
}

QSslCertificate NvHTTP::serverCert()
{
    return m_ServerCert;
}

uint16_t NvHTTP::httpPort()
{
    return m_BaseUrlHttp.port();
}

uint16_t NvHTTP::httpsPort()
{
    return m_BaseUrlHttps.port();
}

bool NvHTTP::useTrueUid()
{
    return m_UseTrueUid;
}

QVector<int>
NvHTTP::parseQuad(QString quad)
{
    QVector<int> ret;

    // Return an empty vector for old GFE versions
    // that were missing GfeVersion.
    if (quad.isEmpty()) {
        return ret;
    }

    QStringList parts = quad.split(".");
    ret.reserve(parts.length());
    for (int i = 0; i < parts.length(); i++)
    {
        ret.append(parts.at(i).toInt());
    }

    return ret;
}

int
NvHTTP::getCurrentGame(QString serverInfo)
{
    // GFE 2.8 started keeping currentgame set to the last game played. As a result, it no longer
    // has the semantics that its name would indicate. To contain the effects of this change as much
    // as possible, we'll force the current game to zero if the server isn't in a streaming session.
    QString serverState = getXmlString(serverInfo, "state");
    if (serverState.endsWith("_SERVER_BUSY"))
    {
        return getXmlString(serverInfo, "currentgame").toInt();
    }
    else
    {
        return 0;
    }
}

QString
NvHTTP::getServerInfo(NvLogLevel logLevel, bool fastFail)
{
    QString serverInfo;

    // Check if we have a CA-trusted host or a pinned cert and HTTPS port for this host yet
    if ((m_PreferHttps || !m_ServerCert.isNull()) && httpsPort() != 0)
    {
        try
        {
            // Always try HTTPS first, since it properly reports
            // pairing status (and a few other attributes).
            serverInfo = openConnectionToString(m_BaseUrlHttps,
                                                "serverinfo",
                                                nullptr,
                                                fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                                logLevel);
            // Throws if the request failed
            verifyResponseStatus(serverInfo);
        }
        catch (const GfeHttpResponseException& e)
        {
            if (e.getStatusCode() == 401)
            {
                // Client is not paired (TLS succeeded, HTTP returned 401), fallback to HTTP
                serverInfo = openConnectionToString(m_BaseUrlHttp,
                                                    "serverinfo",
                                                    nullptr,
                                                    fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                                    logLevel);
                verifyResponseStatus(serverInfo);
            }
            else
            {
                // Rethrow real errors
                throw e;
            }
        }
    }
    else
    {
        // Only use HTTP prior to pairing or fetching HTTPS port
        serverInfo = openConnectionToString(m_BaseUrlHttp,
                                            "serverinfo",
                                            nullptr,
                                            fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                            logLevel);
        verifyResponseStatus(serverInfo);

        // Populate the HTTPS port
        uint16_t httpsPort = getXmlString(serverInfo, "HttpsPort").toUShort();
        if (httpsPort == 0) {
            httpsPort = DEFAULT_HTTPS_PORT;
        }
        setHttpsPort(httpsPort);

        // If we just needed to determine the HTTPS port, we'll try again over
        // HTTPS now that we have the port number
        if (m_PreferHttps || !m_ServerCert.isNull()) {
            return getServerInfo(logLevel, fastFail);
        }
    }

    return serverInfo;
}

void
NvHTTP::startApp(QString verb,
                 bool isGfe,
                 int appId,
                 PSTREAM_CONFIGURATION streamConfig,
                 bool sops,
                 bool localAudio,
                 int gamepadMask,
                 bool persistGameControllersOnDisconnect,
                 QString& rtspSessionUrl)
{
    int riKeyId;

    memcpy(&riKeyId, streamConfig->remoteInputAesIv, sizeof(riKeyId));
    riKeyId = qFromBigEndian(riKeyId);

    QString response =
            openConnectionToString(m_BaseUrlHttps,
                                   verb,
                                   "appid="+QString::number(appId)+
                                   "&mode="+QString::number(streamConfig->width)+"x"+
                                   QString::number(streamConfig->height)+"x"+
                                   // Using an FPS value over 60 causes SOPS to default to 720p60,
                                   // so force it to 0 to ensure the correct resolution is set. We
                                   // used to use 60 here but that locked the frame rate to 60 FPS
                                   // on GFE 3.20.3. We don't need this hack for Sunshine.
                                   QString::number((streamConfig->fps > 60 && isGfe) ? 0 : streamConfig->fps)+
                                   "&additionalStates=1&sops="+QString::number(sops ? 1 : 0)+
                                   "&rikey="+QByteArray(streamConfig->remoteInputAesKey, sizeof(streamConfig->remoteInputAesKey)).toHex()+
                                   "&rikeyid="+QString::number(riKeyId)+
                                   ((streamConfig->supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) ?
                                       "&hdrMode=1&clientHdrCapVersion=0&clientHdrCapSupportedFlagsInUint32=0&clientHdrCapMetaDataId=NV_STATIC_METADATA_TYPE_1&clientHdrCapDisplayData=0x0x0x0x0x0x0x0x0x0x0" :
                                        "")+
                                   "&localAudioPlayMode="+QString::number(localAudio ? 1 : 0)+
                                   "&surroundAudioInfo="+QString::number(SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(streamConfig->audioConfiguration))+
                                   "&remoteControllersBitmap="+QString::number(gamepadMask)+
                                   "&gcmap="+QString::number(gamepadMask)+
                                   "&gcpersist="+QString::number(persistGameControllersOnDisconnect ? 1 : 0)+
                                   LiGetLaunchUrlQueryParameters(),
                                   LAUNCH_TIMEOUT_MS);

    qInfo() << "Launch response:" << response;

    // Throws if the request failed
    verifyResponseStatus(response);

    rtspSessionUrl = getXmlString(response, "sessionUrl0");
}

void
NvHTTP::quitApp()
{
    QString response =
            openConnectionToString(m_BaseUrlHttps,
                                   "cancel",
                                   nullptr,
                                   QUIT_TIMEOUT_MS);

    qInfo() << "Quit response:" << response;

    // Throws if the request failed
    verifyResponseStatus(response);

    // Newer GFE versions will just return success even if quitting fails
    // if we're not the original requester.
    if (getCurrentGame(getServerInfo(NvHTTP::NVLL_ERROR)) != 0) {
        // Generate a synthetic GfeResponseException letting the caller know
        // that they can't kill someone else's stream.
        throw GfeHttpResponseException(599, "");
    }
}

QVector<NvDisplayMode>
NvHTTP::getDisplayModeList(QString serverInfo)
{
    QXmlStreamReader xmlReader(serverInfo);
    configureXmlReader(xmlReader);
    QVector<NvDisplayMode> modes;

    if (xmlReader.readNextStartElement() && XML_NAME_EQUALS(xmlReader.name(), "root")) {
        while (xmlReader.readNextStartElement()) {
            if (XML_NAME_EQUALS(xmlReader.name(), "SupportedDisplayMode")) {
                while (xmlReader.readNextStartElement()) {
                    if (XML_NAME_EQUALS(xmlReader.name(), "DisplayMode")) {
                        NvDisplayMode mode = {};
                        while (xmlReader.readNextStartElement()) {
                            auto name = xmlReader.name();
                            if (XML_NAME_EQUALS(name, "Width")) {
                                mode.width = xmlReader.readElementText().toInt();
                            }
                            else if (XML_NAME_EQUALS(name, "Height")) {
                                mode.height = xmlReader.readElementText().toInt();
                            }
                            else if (XML_NAME_EQUALS(name, "RefreshRate")) {
                                mode.refreshRate = xmlReader.readElementText().toInt();
                            }
                            else {
                                xmlReader.skipCurrentElement();
                            }
                        }
                        if (xmlReader.hasError()) {
                            break;
                        }
                        modes.append(mode);
                    }
                    else {
                        xmlReader.skipCurrentElement();
                    }
                }
            }
            else {
                xmlReader.skipCurrentElement();
            }
        }
    }

    if (xmlReader.hasError()) {
        qWarning() << "Invalid serverinfo XML:" << xmlReader.errorString();
        modes.clear();
    }

    return modes;
}

QVector<NvApp>
NvHTTP::getAppList()
{
    QString appxml = openConnectionToString(m_BaseUrlHttps,
                                            "applist",
                                            nullptr,
                                            REQUEST_TIMEOUT_MS,
                                            NvLogLevel::NVLL_ERROR);
    verifyResponseStatus(appxml);

    QXmlStreamReader xmlReader(appxml);
    configureXmlReader(xmlReader);
    QVector<NvApp> apps;
    if (xmlReader.readNextStartElement() && XML_NAME_EQUALS(xmlReader.name(), "root")) {
        while (xmlReader.readNextStartElement()) {
            if (XML_NAME_EQUALS(xmlReader.name(), "App")) {
                NvApp app;
                while (xmlReader.readNextStartElement()) {
                    auto name = xmlReader.name();
                    if (XML_NAME_EQUALS(name, "AppTitle")) {
                        // If an app has no name, Sunshine may send us <AppTitle/>,
                        // which readElementText() returns as a null QString.
                        // We want to treat this as an empty QString instead, so we
                        // will explicitly convert it. An empty string will satisfy
                        // NvApp's isInitialized() check.
                        QString title = xmlReader.readElementText();
                        if (title.isNull()) {
                            title = "";
                        }
                        app.name = title;
                    }
                    else if (XML_NAME_EQUALS(name, "ID")) {
                        app.id = xmlReader.readElementText().toInt();
                    }
                    else if (XML_NAME_EQUALS(name, "IsHdrSupported")) {
                        app.hdrSupported = xmlReader.readElementText() == "1";
                    }
                    else if (XML_NAME_EQUALS(name, "IsAppCollectorGame")) {
                        app.isAppCollectorGame = xmlReader.readElementText() == "1";
                    }
                    else {
                        xmlReader.skipCurrentElement();
                    }
                }

                if (xmlReader.hasError()) {
                    break;
                }

                // We must have a valid app before appending it
                if (!app.isInitialized()) {
                    qWarning() << "Invalid applist XML: incomplete app entry";
                    throw std::runtime_error("Invalid applist XML");
                }

                apps.append(app);
            }
            else {
                xmlReader.skipCurrentElement();
            }
        }
    }

    if (xmlReader.hasError()) {
        qWarning() << "Invalid applist XML:" << xmlReader.errorString();
        throw std::runtime_error("Invalid applist XML");
    }

    return apps;
}

void
NvHTTP::verifyResponseStatus(QString xml)
{
    QXmlStreamReader xmlReader(xml);
    configureXmlReader(xmlReader);

    while (xmlReader.readNextStartElement())
    {
        if (XML_NAME_EQUALS(xmlReader.name(), "root"))
        {
            // Status code can be 0xFFFFFFFF in some rare cases on GFE 3.20.3, and
            // QString::toInt() will fail in that case, so use QString::toUInt()
            // and cast the result to an int instead.
            int statusCode = (int)xmlReader.attributes().value("status_code").toUInt();
            if (statusCode == 200)
            {
                // Successful
                return;
            }
            else
            {
                QString statusMessage = xmlReader.attributes().value("status_message").toString();
                if (statusCode != 401) {
                    // 401 is expected for unpaired PCs when we fetch serverinfo over HTTPS
                    qWarning() << "Request failed:" << statusCode << statusMessage;
                }
                if (statusCode == -1 && statusMessage == "Invalid") {
                    // Special case handling an audio capture error which GFE doesn't
                    // provide any useful status message for.
                    statusCode = 418;
                    statusMessage = tr("Missing audio capture device. Reinstalling GeForce Experience should resolve this error.");
                }
                throw GfeHttpResponseException(statusCode, statusMessage);
            }
        }
    }

    throw GfeHttpResponseException(-1, "Malformed XML (missing root element)");
}

QImage
NvHTTP::getBoxArt(int appId)
{
    QNetworkReply* reply = openConnection(m_BaseUrlHttps,
                                          "appasset",
                                          "appid="+QString::number(appId)+
                                          "&AssetType=2&AssetIdx=0",
                                          REQUEST_TIMEOUT_MS,
                                          NvLogLevel::NVLL_VERBOSE);
    QImage image = QImageReader(reply).read();
    delete reply;

    return image;
}

QByteArray
NvHTTP::getXmlStringFromHex(QString xml,
                            QString tagName)
{
    return QByteArray::fromHex(getXmlString(xml, tagName).toUtf8());
}

QString
NvHTTP::getXmlString(QString xml,
                     QString tagName)
{
    QXmlStreamReader xmlReader(xml);
    configureXmlReader(xmlReader);

    while (!xmlReader.atEnd())
    {
        if (xmlReader.readNext() != QXmlStreamReader::StartElement)
        {
            continue;
        }

        if (xmlReader.name() == tagName)
        {
            return xmlReader.readElementText();
        }
    }

    return QString();
}

void NvHTTP::handleSslErrors(QNetworkReply* reply, const QList<QSslError>& errors)
{
    if (m_ServerCert.isNull()) {
        return;
    }

    bool ignoreErrors = true;
    for (const QSslError& error : errors) {
        if (m_ServerCert != error.certificate()) {
            ignoreErrors = false;
            break;
        }
    }

    if (ignoreErrors) {
        reply->ignoreSslErrors(errors);
        return;
    }

    // Allow a renewed single self-signed certificate that retains the same SPKI
    QList<QSslCertificate> peerChain = reply->sslConfiguration().peerCertificateChain();
    if (peerChain.size() != 1) {
        return;
    }

    const QSslCertificate& peerCert = peerChain.first();
    if (peerCert.isNull()) {
        return;
    }

    for (const QSslError& error : errors) {
        if (peerCert != error.certificate()) {
            return;
        }
    }

    if (isSameSelfSignedSpki(m_ServerCert, peerCert)) {
        reply->ignoreSslErrors(errors);
    }
}

QString
NvHTTP::openConnectionToString(QUrl baseUrl,
                               QString command,
                               QString arguments,
                               int timeoutMs,
                               NvLogLevel logLevel)
{
    QNetworkReply* reply = openConnection(baseUrl, command, arguments, timeoutMs, logLevel);
    QString ret;

    QTextStream stream(reply);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    stream.setEncoding(QStringConverter::Utf8);
#else
    stream.setCodec("UTF-8");
#endif

    ret = stream.readAll();
    delete reply;

    return ret;
}

QByteArray
NvHTTP::openConnectionToByteArray(QUrl url,
                                  const QByteArray* postBody,
                                  QString contentType,
                                  int timeoutMs,
                                  NvLogLevel logLevel)
{
    QNetworkReply* reply = openConnection(url, postBody, contentType, timeoutMs, logLevel);
    QByteArray ret = reply->readAll();
    delete reply;

    return ret;
}

QNetworkReply*
NvHTTP::openConnection(QUrl baseUrl,
                       QString command,
                       QString arguments,
                       int timeoutMs,
                       NvLogLevel logLevel)
{
    // Build a URL for the request
    QUrl url(baseUrl);
    url.setPath("/" + command);

    // Use a placeholder UID for GFE allow them to quit games for each other.
    url.setQuery("uniqueid=" + (m_UseTrueUid ? IdentityManager::get()->getUniqueId() : "0123456789ABCDEF") +
                 "&uuid=" + QUuid::createUuid().toRfc4122().toHex() +
                 ((arguments != nullptr) ? ("&" + arguments) : ""));

    return openConnection(url, nullptr, QString(), timeoutMs, logLevel);
}

QNetworkReply*
NvHTTP::openConnection(QUrl url,
                       const QByteArray* postBody,
                       QString contentType,
                       int timeoutMs,
                       NvLogLevel logLevel)
{
    // Port must be set
    Q_ASSERT(url.port(0) != 0);

    QNetworkRequest request(url);

    // Add our client certificate and disable TLS session resumption so every
    // HTTPS request performs a full handshake against the current trust policy.
    QSslConfiguration sslConfig = IdentityManager::get()->getSslConfig();
    sslConfig.setSslOption(QSsl::SslOptionDisableSessionTickets, true);
    sslConfig.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    sslConfig.setSslOption(QSsl::SslOptionDisableSessionPersistence, true);
    request.setSslConfiguration(sslConfig);

    // Never follow HTTP/HTTPS redirects
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);

    // Never store or send HTTP cookies
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // Disable HTTP/2 (GFE 3.22 doesn't like it) and Qt 6 enables it by default
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
#endif


    // Use fine-grained idle timeouts to avoid calling QNetworkAccessManager::clearAccessCache(),
    // which tears down the NAM's global thread each time. We must not keep persistent connections
    // or GFE will puke.
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    request.setAttribute(QNetworkRequest::ConnectionCacheExpiryTimeoutSecondsAttribute, -1);
#elif QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    request.setAttribute(QNetworkRequest::ConnectionCacheExpiryTimeoutSecondsAttribute, 0);
#endif

    auto sslErrorsConnection = connect(m_Nam, &QNetworkAccessManager::sslErrors, this, &NvHTTP::handleSslErrors);
    QNetworkReply* reply;
    if (postBody != nullptr) {
        if (!contentType.isEmpty()) {
            request.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
        }
        reply = m_Nam->post(request, *postBody);
    }
    else {
        reply = m_Nam->get(request);
    }
    QEventLoop loop;

    // Connect the quit signals
    connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, &loop, &QEventLoop::quit);

    // Enforce a transfer timeout if requested
    if (timeoutMs) {
        QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    // Time the request to distinguish a slow response from an unreachable host
    auto* connectTimer = new QTimer(reply);
    connectTimer->setSingleShot(true);
    connect(connectTimer, &QTimer::timeout, reply, [reply, logLevel, url]() {
        if (!reply->isFinished()) {
            if (logLevel >= NvLogLevel::NVLL_ERROR) {
                qWarning() << "Aborting timed out connection for" << url.toString();
            }

            reply->setProperty("timeout_reason", "connection_timeout");
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::requestSent, connectTimer, &QTimer::stop);
    connectTimer->start(REQUEST_TIMEOUT_MS);
#endif

    if (logLevel >= NvLogLevel::NVLL_VERBOSE) {
        qInfo() << "Executing request:" << url.toString();
    }
    loop.exec(QEventLoop::ExcludeUserInputEvents);

    // Abort the request if it timed out
    if (!reply->isFinished())
    {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            qWarning() << "Aborting timed out request for" << url.toString();
        }
        reply->abort();
    }

#if QT_VERSION < QT_VERSION_CHECK(6, 3, 0)
    // If we couldn't use fine-grained connection idle timeouts, kill them all now
    m_Nam->clearAccessCache();
#endif
    disconnect(sslErrorsConnection);

    // Handle error
    if (reply->error() != QNetworkReply::NoError)
    {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            qWarning() << url.path() << "request failed with error:" << reply->error();
        }

        if (reply->error() == QNetworkReply::OperationCanceledError) {
            QString reason = reply->property("timeout_reason").toString();
            QtNetworkReplyException exception(QNetworkReply::TimeoutError,
                                              reason == "connection_timeout" ?
                                                  "Connection timed out" :
                                                  "Request timed out");
            delete reply;
            throw exception;
        }
        else {
            QtNetworkReplyException exception(reply->error(), reply->errorString());
            delete reply;
            throw exception;
        }
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    // The requestSent signal must have stopped the timer for any successful request,
    // otherwise we could falsely time out a slow response when we connected fine.
    Q_ASSERT(!connectTimer->isActive());
#endif

    // Reject HTTP/HTTPS redirects explicitly because ManualRedirectPolicy leaves
    // reply->error() as QNetworkReply::NoError for 3xx responses.
    QVariant statusCodeAttr = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    int httpStatusCode = statusCodeAttr.isValid() ? statusCodeAttr.toInt() : 0;
    if (reply->attribute(QNetworkRequest::RedirectionTargetAttribute).isValid() ||
        (httpStatusCode >= 300 && httpStatusCode < 400)) {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            qWarning() << url.path() << "request received unexpected HTTP redirect:" << httpStatusCode;
        }

        QtNetworkReplyException exception(QNetworkReply::ProtocolFailure,
                                          httpStatusCode != 0 ?
                                              QString("Unexpected HTTP redirect (%1)").arg(httpStatusCode) :
                                              QString("Unexpected HTTP redirect"));
        delete reply;
        throw exception;
    }

    // If a self-signed server renewed its certificate using the same keypair,
    // update m_ServerCert so callers (such as NvComputer) persist the new cert.
    if (!m_ServerCert.isNull() && url.scheme() == "https") {
        QList<QSslCertificate> peerChain = reply->sslConfiguration().peerCertificateChain();
        if (peerChain.size() == 1) {
            const QSslCertificate& peerCert = peerChain.first();
            if (!peerCert.isNull() && peerCert != m_ServerCert &&
                isSameSelfSignedSpki(m_ServerCert, peerCert)) {
                qInfo() << "Updating pinned server certificate after same-key renewal for" << m_Address.toString();
                m_ServerCert = peerCert;
            }
        }
    }

    return reply;
}
