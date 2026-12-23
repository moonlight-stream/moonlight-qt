#include "nvpairingmanager.h"
#include "nvcomputer.h"

#include <Limelight.h>

#include <QDebug>
#include <QScopedPointer>
#include <QUrl>

namespace {
struct PairingContextDeleter
{
    static inline void cleanup(PPAIRING_CONTEXT ctx)
    {
        LiFreePairingContext(ctx);
    }
};

struct HttpRequestDataDeleter
{
    static inline void cleanup(PHTTP_REQUEST_DATA req)
    {
        LiFreeHttpRequestData(req);
    }
};
}

NvPairingManager::ComputerSnapshot::ComputerSnapshot(NvComputer* computer)
{
    QReadLocker lock(&computer->lock);
    activeAddress = computer->activeAddress;
    activeHttpsPort = computer->activeHttpsPort;
    serverCert = computer->serverCert;
    useTrueUid = !computer->isNvidiaServerSoftware;
    isCaTrusted = computer->isCaTrustedIdentity();
    serverId = computer->serverId;
}

NvPairingManager::NvPairingManager(const ComputerSnapshot& snapshot) :
    m_Http(snapshot.activeAddress,
           snapshot.activeHttpsPort,
           snapshot.serverCert,
           snapshot.useTrueUid,
           nullptr,
           snapshot.isCaTrusted),
    m_ExpectedServerId(snapshot.serverId)
{
}

NvPairingManager::NvPairingManager(NvComputer* computer) :
    NvPairingManager(ComputerSnapshot(computer))
{
}

NvPairingManager::~NvPairingManager()
{
}

NvPairingManager::PairState
NvPairingManager::pair(QString appVersion, QString pin, QSslCertificate& serverCert)
{
    QByteArray uniqueIdUtf8 = m_Http.useTrueUid() ? IdentityManager::get()->getUniqueId().toUtf8()
                                                   : QByteArray("0123456789ABCDEF");
    QByteArray pinUtf8 = pin.toUtf8();
    QByteArray clientCertPem = IdentityManager::get()->getCertificate();
    QByteArray clientKeyPem = IdentityManager::get()->getPrivateKey();
    QByteArray appVersionUtf8 = appVersion.toUtf8();
    QByteArray expectedServerIdUtf8 = m_ExpectedServerId.toUtf8();
    QByteArray serverAddressUtf8 = m_Http.address().address().toUtf8();

    PAIRING_CONFIG config = {};
    config.uniqueId = uniqueIdUtf8.constData();
    config.pin = pinUtf8.constData();
    config.clientCertPem = clientCertPem.constData();
    config.clientKeyPem = clientKeyPem.constData();
    config.appVersion = appVersion.isEmpty() ? nullptr : appVersionUtf8.constData();
    if (!m_ExpectedServerId.isEmpty()) {
        config.expectedServerId = expectedServerIdUtf8.constData();
        config.serverAddress = serverAddressUtf8.constData();
        config.httpsPort = m_Http.httpsPort();
    }

    QScopedPointer<PAIRING_CONTEXT, PairingContextDeleter> ctx(LiAllocatePairingContext(&config));
    if (!ctx) {
        qCritical() << "Failed to allocate pairing context";
        return PairState::FAILED;
    }

    auto buildRequestUrl = [this](const HTTP_REQUEST_DATA* reqData) {
        QUrl url(reqData->useHttps ? m_Http.m_BaseUrlHttps : m_Http.m_BaseUrlHttp);
        if (reqData->path != nullptr) {
            url.setPath(QString::fromUtf8(reqData->path));
        }
        if (reqData->query != nullptr) {
            url.setQuery(QString::fromUtf8(reqData->query));
        }
        return url;
    };

    QByteArray prevBody;
    QSslCertificate pinnedServerCert;
    int status = LI_PS_SEND_REQ;

    while (true) {
        PHTTP_REQUEST_DATA reqData = nullptr;
        const uint8_t* prevBodyPtr = prevBody.isEmpty() ? nullptr
                                                        : reinterpret_cast<const uint8_t*>(prevBody.constData());
        status = LiNextPairingStep(ctx.data(), &reqData, prevBodyPtr, static_cast<size_t>(prevBody.size()));
        if (status != LI_PS_SEND_REQ || reqData == nullptr) {
            break;
        }

        QScopedPointer<HTTP_REQUEST_DATA, HttpRequestDataDeleter> req(reqData);

        if (req->useHttps) {
            if (req->unverifiedCertPem != nullptr) {
                pinnedServerCert = QSslCertificate(QByteArray(req->unverifiedCertPem));
                if (pinnedServerCert.isNull()) {
                    Q_ASSERT(!pinnedServerCert.isNull());
                    qCritical() << "Failed to parse plaincert";
                    prevBody.clear();
                    continue;
                }

                // Temporarily pin this self-signed cert for TLS until pairing is complete.
                // If successful, we will propagate the cert into the NvComputer object and persist it.
                m_Http.setServerCert(pinnedServerCert);
            }
            else {
                // CA-issued cert: leave serverCert empty so Qt enforces full OS CA and hostname validation.
                pinnedServerCert = QSslCertificate();
                m_Http.setServerCert(QSslCertificate());
            }
        }

        QUrl url = buildRequestUrl(req.data());
        QByteArray postBody;
        const QByteArray* postBodyPtr = nullptr;
        if (req->postBody != nullptr) {
            postBody = QByteArray::fromRawData(reinterpret_cast<const char*>(req->postBody),
                                               static_cast<int>(req->postBodyLength));
            postBodyPtr = &postBody;
        }

        QString contentType = req->contentType != nullptr ? QString::fromUtf8(req->contentType) : QString();

        try {
            prevBody = m_Http.openConnectionToByteArray(url,
                                                        postBodyPtr,
                                                        contentType,
                                                        static_cast<int>(req->timeoutMs));
            if (m_Http.httpsPort() == 0 && qstrcmp(req->path, "/serverinfo") == 0) {
                uint16_t discoveredHttpsPort = NvHTTP::getXmlString(QString::fromUtf8(prevBody), "HttpsPort").toUShort();
                m_Http.setHttpsPort(discoveredHttpsPort != 0 ? discoveredHttpsPort : DEFAULT_HTTPS_PORT);
            }
        }
        catch (...) {
            PHTTP_REQUEST_DATA unpairReqData = nullptr;
            int errStatus = LiNextPairingStep(ctx.data(), &unpairReqData, nullptr, 0);
            if (errStatus == LI_PS_SEND_REQ && unpairReqData != nullptr) {
                QScopedPointer<HTTP_REQUEST_DATA, HttpRequestDataDeleter> unpairReq(unpairReqData);
                try {
                    m_Http.openConnectionToByteArray(buildRequestUrl(unpairReq.data()),
                                                     nullptr,
                                                     QString(),
                                                     static_cast<int>(unpairReq->timeoutMs));
                }
                catch (...) {}
                throw;
            }
            else if (errStatus != LI_PS_MISSING_RESP) {
                // If an /unpair cleanup request itself failed, preserve the underlying terminal error.
                status = errStatus;
                break;
            }
            else {
                throw;
            }
        }
    }

    switch (status) {
    case LI_PS_OK:
        if (!NvComputer::isCaTrustedServerId(m_ExpectedServerId) && pinnedServerCert.isNull()) {
            return PairState::FAILED;
        }
        serverCert = pinnedServerCert;
        return PairState::PAIRED;
    case LI_PS_INCORRECT_PIN:
        return PairState::PIN_WRONG;
    case LI_PS_ALREADY_IN_PROGRESS:
        return PairState::ALREADY_IN_PROGRESS;
    default:
        return PairState::FAILED;
    }
}
