#include "identitymanager.h"
#include "utils.h"

#include <Limelight.h>

#include <QDebug>
#include <QScopedPointer>
#include <QSslSocket>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/opensslv.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
#define OpenSSL_version_num() SSLeay()
#endif

#define SER_UNIQUEID "uniqueid"
#define SER_CERT "certificate"
#define SER_KEY "key"

namespace {
struct ClientKeyPairDeleter
{
    static inline void cleanup(PCLIENT_KEYPAIR keyPair)
    {
        LiFreeClientKeyPair(keyPair);
    }
};
}

IdentityManager* IdentityManager::s_Im = nullptr;

IdentityManager*
IdentityManager::get()
{
    // This will always be called first on the main thread,
    // so it's safe to initialize without locks.
    if (s_Im == nullptr) {
        s_Im = new IdentityManager();
    }

    return s_Im;
}

void IdentityManager::createCredentials(QSettings& settings)
{
    QByteArray keyAlgo = qgetenv("CLIENT_KEY_ALGORITHM").trimmed();
    QByteArray keyParam = qgetenv("CLIENT_KEY_PARAMETER").trimmed();
    QScopedPointer<CLIENT_KEYPAIR, ClientKeyPairDeleter> keyPair;

    if (!keyAlgo.isEmpty()) {
        CLIENT_KEYPAIR_CONFIG config = {};
        config.algorithm = keyAlgo.constData();
        config.parameter = keyParam.isEmpty() ? nullptr : keyParam.constData();

        keyPair.reset(LiGenerateClientKeyPair(&config));
        if (!keyPair) {
            qWarning() << "Failed to generate custom client key for algorithm" << keyAlgo
                       << "with parameter" << keyParam << "- falling back to default";
        }
    }
    else if (!keyParam.isEmpty()) {
        qWarning() << "Ignoring CLIENT_KEY_PARAMETER without CLIENT_KEY_ALGORITHM:" << keyParam;
    }

    if (!keyPair) {
        keyPair.reset(LiGenerateClientKeyPair(nullptr));
        if (!keyPair) {
            qFatal("Failed to generate client keypair");
        }
    }

    m_CachedPrivateKey = QByteArray(keyPair->clientKeyPem);
    m_CachedSslKey = QSslKey();

    m_CachedPemCert = QByteArray(keyPair->clientCertPem);
    m_CachedSslCert = QSslCertificate();

    keyPair.reset();

    // Check that the new keypair is valid before persisting it
    if (getSslCertificate().isNull()) {
        qFatal("Newly generated certificate is unreadable");
    }
    if (getSslKey().isNull()) {
        qFatal("Newly generated private key is unreadable");
    }

    settings.setValue(SER_CERT, m_CachedPemCert);
    settings.setValue(SER_KEY, m_CachedPrivateKey);

    qInfo() << "Wrote new identity credentials to settings";
}

IdentityManager::IdentityManager()
{
    QSettings settings;

    m_CachedPemCert = settings.value(SER_CERT).toByteArray();
    m_CachedPrivateKey = settings.value(SER_KEY).toByteArray();

    if (m_CachedPemCert.isEmpty() || m_CachedPrivateKey.isEmpty()) {
        qInfo() << "No existing credentials found";
        createCredentials(settings);
    }
    else if (getSslCertificate().isNull()) {
        qWarning() << "Certificate is unreadable";
        createCredentials(settings);
    }
    else if (getSslKey().isNull()) {
        qWarning() << "Private key is unreadable";
        createCredentials(settings);
    }

    // We should have valid credentials now. If not, we're screwed
    if (getSslCertificate().isNull()) {
        qFatal("Certificate is unreadable");
    }
    if (getSslKey().isNull()) {
        qFatal("Private key is unreadable");
    }

    // Load the unique ID from settings
    m_CachedUniqueId = settings.value(SER_UNIQUEID).toString();
    if (!m_CachedUniqueId.isEmpty()) {
        qInfo() << "Loaded unique ID from settings:" << m_CachedUniqueId;
    }
    else {
        // Generate a new unique ID in base 16
        uint64_t uid;
        RAND_bytes(reinterpret_cast<unsigned char*>(&uid), sizeof(uid));
        m_CachedUniqueId = QString::number(uid, 16);

        qInfo() << "Generated new unique ID:" << m_CachedUniqueId;

        settings.setValue(SER_UNIQUEID, m_CachedUniqueId);
    }
}

QSslCertificate
IdentityManager::getSslCertificate()
{
    if (m_CachedSslCert.isNull()) {
        m_CachedSslCert = QSslCertificate(m_CachedPemCert);
    }
    return m_CachedSslCert;
}

QSslKey
IdentityManager::getSslKey()
{
    if (m_CachedSslKey.isNull()) {
        QSslCertificate cert = getSslCertificate();
        if (cert.isNull() || m_CachedPrivateKey.isEmpty()) {
            return m_CachedSslKey;
        }

        // We can pass the private key directly to QSslKey if it's not opaque.
        //
        // If it's opaque (an algorithm unknown to Qt), we read it using OpenSSL
        // and pass the resulting EVP_PKEY directly to the QSslKey constructor,
        // which also takes ownership of it.
        QSsl::KeyAlgorithm keyAlg = cert.publicKey().algorithm();
        if (keyAlg != QSsl::Opaque) {
            m_CachedSslKey = QSslKey(m_CachedPrivateKey, keyAlg);
        }
        else if (static_cast<unsigned long>(QSslSocket::sslLibraryVersionNumber()) == OpenSSL_version_num()) {
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
            BIO* bio = BIO_new_mem_buf(const_cast<char*>(m_CachedPrivateKey.constData()), static_cast<int>(m_CachedPrivateKey.size()));
#else
            BIO* bio = BIO_new_mem_buf(m_CachedPrivateKey.constData(), static_cast<int>(m_CachedPrivateKey.size()));
#endif
            THROW_BAD_ALLOC_IF_NULL(bio);

            EVP_PKEY* pk = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
            BIO_free(bio);
            if (pk != nullptr) {
                m_CachedSslKey = QSslKey(reinterpret_cast<Qt::HANDLE>(pk), QSsl::PrivateKey);
            }
        }
        else {
            qWarning() << "Key cannot be imported due to mismatch with Qt OpenSSL version!";
        }
    }
    return m_CachedSslKey;
}

QSslConfiguration
IdentityManager::getSslConfig()
{
    QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
    sslConfig.setLocalCertificate(getSslCertificate());
    sslConfig.setPrivateKey(getSslKey());
    return sslConfig;
}

QString
IdentityManager::getUniqueId()
{
    return m_CachedUniqueId;
}

QByteArray
IdentityManager::getCertificate()
{
    return m_CachedPemCert;
}

QByteArray
IdentityManager::getPrivateKey()
{
    return m_CachedPrivateKey;
}
