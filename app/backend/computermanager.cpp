#include "computermanager.h"
#include "boxartmanager.h"
#include "identitymanager.h"
#include "nvhttp.h"
#include "nvpairingmanager.h"

#include <Limelight.h>
#include <QtEndian>

#include <QThread>
#include <QThreadPool>
#include <QRunnable>
#include <QScopedPointer>
#include <QSet>
#include <QSettings>
#include <QCoreApplication>
#include <QSslCertificate>
#include <QSslError>
#include <QUrl>

#include <algorithm>
#include <utility>

#define SER_HOSTS "hosts"
#define SER_HOSTS_BACKUP "hostsbackup"

#define IDENTITY_POLL_TIMEOUT_MS 2000
#define IDENTITY_ADD_TIMEOUT_MS 5000

struct ServerIdentityDeleter
{
    static inline void cleanup(PSERVER_IDENTITY id)
    {
        LiFreeServerIdentity(id);
    }
};

struct VerifiedServerIdentity
{
    QString serverId;
    bool valid = false;
    int status = LI_SID_FAILED;
};

static VerifiedServerIdentity fetchVerifiedServerIdentity(const NvAddress& address,
                                                          uint16_t httpsPort,
                                                          uint32_t timeoutMs)
{
    VerifiedServerIdentity out;
    PSERVER_IDENTITY rawId = nullptr;
    QByteArray addrUtf8 = address.address().toUtf8();
    QByteArray clientCertPem = IdentityManager::get()->getCertificate();
    QByteArray clientKeyPem = IdentityManager::get()->getPrivateKey();

    SERVER_IDENTITY_CONFIG config = {};
    config.address = addrUtf8.constData();
    config.httpsPort = httpsPort;
    config.timeoutMs = timeoutMs;
    config.clientCertPem = clientCertPem.constData();
    config.clientKeyPem = clientKeyPem.constData();

    out.status = LiFetchServerIdentity(&config, &rawId);
    QScopedPointer<SERVER_IDENTITY, ServerIdentityDeleter> id(rawId);

    if (out.status == LI_SID_OK && id && id->serverId != nullptr) {
        out.serverId = QString::fromUtf8(id->serverId);
        out.valid = true;
        return out;
    }

    if (out.status == LI_SID_VERIFY_TRUST && id && id->serverId != nullptr && id->peerCertChainPem != nullptr) {
        QList<QSslCertificate> chain = QSslCertificate::fromData(QByteArray(id->peerCertChainPem));
        if (chain.isEmpty()) {
            qWarning() << "Failed to parse peer certificate chain for" << address.address();
            return out;
        }

        // Verify CA chain trust, validity dates, and hostname match against the OS trust store
        QList<QSslError> errors = QSslCertificate::verify(chain, address.address());
        if (!errors.isEmpty()) {
            qWarning() << "CA trust verification failed for" << address.address() << ":" << errors;
            return out;
        }

        out.serverId = QString::fromUtf8(id->serverId);
        out.valid = true;
        return out;
    }

    return out;
}

static bool legacyPairedCertMatchesIdentity(const QSslCertificate& savedCert,
                                            const NvAddress& address,
                                            uint16_t httpsPort,
                                            const QString& verifiedServerId)
{
    if (savedCert.isNull()) {
        return true;
    }

    QByteArray certPem = savedCert.toPem();
    QByteArray addrUtf8 = address.address().toUtf8();
    PSERVER_IDENTITY rawLegacyId = nullptr;
    int status = LiComputeServerIdentityFromCert(certPem.constData(),
                                                 addrUtf8.constData(),
                                                 httpsPort,
                                                 &rawLegacyId);
    QScopedPointer<SERVER_IDENTITY, ServerIdentityDeleter> legacyId(rawLegacyId);

    return (status == LI_SID_OK || status == LI_SID_VERIFY_TRUST) &&
           legacyId &&
           legacyId->serverId != nullptr &&
           QString::fromUtf8(legacyId->serverId) == verifiedServerId;
}

class PcMonitorThread : public QThread
{
    Q_OBJECT

#define TRIES_BEFORE_OFFLINING 2
#define POLLS_PER_APPLIST_FETCH 10

public:
    PcMonitorThread(ComputerManager* computerManager, QSharedPointer<NvComputer> computer)
        : m_ComputerManager(computerManager),
          m_Computer(computer)
    {
        setObjectName("Polling thread for " + computer->name);
    }

private:
    bool tryPollComputer(QNetworkAccessManager* nam, NvAddress address, bool& changed)
    {
        QString computerUuid;
        QString computerName;
        QString serverId;
        QSslCertificate serverCert;
        bool isNvidiaServerSoftware;
        uint16_t httpsPort;
        {
            QReadLocker lock(&m_Computer->lock);
            computerUuid = m_Computer->uuid;
            computerName = m_Computer->name;
            serverId = m_Computer->serverId;
            serverCert = m_Computer->serverCert;
            isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
            httpsPort = (m_Computer->state == NvComputer::CS_ONLINE && address == m_Computer->activeAddress)
                            ? m_Computer->activeHttpsPort
                            : 0;
        }

        bool isCaTrusted = NvComputer::isCaTrustedServerId(serverId);
        NvHTTP http(address, httpsPort, serverCert, !isNvidiaServerSoftware, nam, isCaTrusted);

        QString serverInfo;
        try {
            serverInfo = http.getServerInfo(NvHTTP::NvLogLevel::NVLL_NONE, true);
        } catch (...) {
            return false;
        }

        NvComputer newState(http, serverInfo);

        if (serverId.isEmpty()) {
            // Unmigrated legacy host: verify legacy uniqueid once, then migrate to the new identity
            if (newState.legacyUniqueId != computerUuid) {
                qInfo() << "Found unexpected PC" << newState.name << "looking for" << computerName;
                return false;
            }

            uint16_t verifiedHttpsPort = http.httpsPort();
            VerifiedServerIdentity verified = fetchVerifiedServerIdentity(address, verifiedHttpsPort, IDENTITY_POLL_TIMEOUT_MS);
            if (!verified.valid) {
                return false;
            }

            if (!legacyPairedCertMatchesIdentity(serverCert, address, verifiedHttpsPort, verified.serverId)) {
                qWarning() << "Saved legacy certificate for" << computerName
                           << "does not match verified identity at" << address.toString();
                return false;
            }

            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                QSharedPointer<NvComputer> owner = m_ComputerManager->findHostByServerIdLocked(verified.serverId);
                if (owner && owner != m_Computer) {
                    QReadLocker ownerLock(&owner->lock);
                    qWarning() << "Refusing to migrate" << computerName
                               << "to server ID already owned by" << owner->name;
                    return false;
                }
            }

            if (NvComputer::isCaTrustedServerId(verified.serverId)) {
                // Re-verify over OS-CA-trusted HTTPS so we don't accept stale pinned-cert or HTTP-only state
                http.setPreferHttps(true);
                http.setServerCert(QSslCertificate());
                try {
                    serverInfo = http.getServerInfo(NvHTTP::NvLogLevel::NVLL_NONE, true);
                } catch (...) {
                    return false;
                }
                newState = NvComputer(http, serverInfo);
                if (newState.legacyUniqueId != computerUuid) {
                    return false;
                }
                if (newState.activeHttpsPort != verifiedHttpsPort) {
                    qWarning() << "HTTPS serverinfo reported unexpected HttpsPort" << newState.activeHttpsPort
                               << "while migrating CA-trusted host" << computerName
                               << "(expected" << verifiedHttpsPort << ")";
                    return false;
                }
            }

            newState.serverId = verified.serverId;

            // Serialize legacy migration under m_Lock (write) so concurrent polling or
            // PendingAddTask calls cannot create duplicate serverIds or disagree on identity.
            QWriteLocker lock(&m_ComputerManager->m_Lock);
            if (m_ComputerManager->m_KnownHosts.value(computerUuid) != m_Computer) {
                return false;
            }

            QSharedPointer<NvComputer> owner = m_ComputerManager->findHostByServerIdLocked(verified.serverId);
            if (owner && owner != m_Computer) {
                QReadLocker ownerLock(&owner->lock);
                qWarning() << "Refusing to migrate" << computerName
                           << "to server ID already owned by" << owner->name;
                return false;
            }

            QString currentServerId;
            QSslCertificate currentServerCert;
            {
                QReadLocker computerLock(&m_Computer->lock);
                currentServerId = m_Computer->serverId;
                currentServerCert = m_Computer->serverCert;
            }

            if (!currentServerId.isEmpty() && currentServerId != verified.serverId) {
                qWarning() << "Host" << computerName << "was already migrated to a different server ID"
                           << currentServerId << "(expected" << verified.serverId << ")";
                return false;
            }

            if (currentServerId.isEmpty() && currentServerCert != serverCert &&
                !legacyPairedCertMatchesIdentity(currentServerCert, address, verifiedHttpsPort, verified.serverId)) {
                qWarning() << "Saved legacy certificate for" << computerName
                           << "changed and no longer matches verified identity at" << address.toString();
                return false;
            }

            changed = m_Computer->update(newState);
            if (currentServerId.isEmpty()) {
                qInfo() << "Migrated host" << computerName << "to server ID" << verified.serverId;
            }
            return true;
        }
        else if (isCaTrusted) {
            if (newState.activeHttpsPort != http.httpsPort()) {
                qWarning() << "HTTPS serverinfo reported unexpected HttpsPort" << newState.activeHttpsPort
                           << "for CA-trusted host" << computerName
                           << "(expected" << http.httpsPort() << ")";
                return false;
            }

            if (httpsPort == 0) {
                // For CA-trusted hosts, verify the CA identity whenever we rediscovered the HTTPS port
                // (startup, offline->online, or switching addresses). Steady-state polls on the active
                // address rely on NvHTTP's strict OS CA + hostname verification.
                VerifiedServerIdentity verified = fetchVerifiedServerIdentity(address, http.httpsPort(), IDENTITY_POLL_TIMEOUT_MS);
                if (!verified.valid || verified.serverId != serverId) {
                    qInfo() << "Found unexpected PC" << newState.name << "looking for" << computerName;
                    return false;
                }
            }

            newState.serverId = serverId;
        }
        else if (serverCert.isNull()) {
            // Unpaired self-signed host: prove private-key possession matches our stored SPKI serverId
            VerifiedServerIdentity verified = fetchVerifiedServerIdentity(address, http.httpsPort(), IDENTITY_POLL_TIMEOUT_MS);
            if (!verified.valid || verified.serverId != serverId) {
                qInfo() << "Found unexpected PC" << newState.name << "looking for" << computerName;
                return false;
            }

            newState.serverId = serverId;
        }
        else {
            // Paired self-signed host: NvHTTP enforced pinned serverCert over HTTPS (no HTTP fallback on TLS error)
            newState.serverId = serverId;
        }

        changed = m_Computer->update(newState);
        return true;
    }

    bool updateAppList(QNetworkAccessManager* nam, bool& changed)
    {
        NvHTTP http(m_Computer.data(), nam);

        QVector<NvApp> appList;

        try {
            appList = http.getAppList();
            if (appList.isEmpty()) {
                return false;
            }
        } catch (...) {
            return false;
        }

        QWriteLocker lock(&m_Computer->lock);
        changed = m_Computer->updateAppList(appList);
        return true;
    }

    void run() override
    {
        // Reduce the power and performance impact of our
        // computer status polling while it's running.
        setPriority(QThread::LowPriority);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        setServiceLevel(QThread::QualityOfService::Eco);
#endif

        // Share the QNetworkAccessManager to conserve resources when polling.
        // Each instance creates a worker thread, so sharing them ensures that
        // we are not spamming a new thread for every single polling attempt.
        //
        // Since QThread inherit the priority of the current thread, this also
        // ensures that the NAM's worker thread will inherit our lower priority.
        QNetworkAccessManager nam;

        // Always fetch the applist the first time
        int pollsSinceLastAppListFetch = POLLS_PER_APPLIST_FETCH;
        while (!isInterruptionRequested()) {
            bool stateChanged = false;
            bool online = false;
            bool wasOnline;
            {
                QReadLocker lock(&m_Computer->lock);
                wasOnline = m_Computer->state == NvComputer::CS_ONLINE;
            }
            for (int i = 0; i < (wasOnline ? TRIES_BEFORE_OFFLINING : 1) && !online; i++) {
                for (auto& address : m_Computer->uniqueAddresses()) {
                    if (isInterruptionRequested()) {
                        return;
                    }

                    if (tryPollComputer(&nam, address, stateChanged)) {
                        if (!wasOnline) {
                            QReadLocker lock(&m_Computer->lock);
                            qInfo() << m_Computer->name << "is now online at" << m_Computer->activeAddress.toString();
                        }
                        online = true;
                        break;
                    }
                }
            }

            // Check if we failed after all retry attempts
            if (!online) {
                QWriteLocker lock(&m_Computer->lock);
                if (m_Computer->state != NvComputer::CS_OFFLINE) {
                    qInfo() << m_Computer->name << "is now offline";
                    m_Computer->state = NvComputer::CS_OFFLINE;
                    stateChanged = true;
                }
            }

            // Grab the applist if it's empty or it's been long enough that we need to refresh
            pollsSinceLastAppListFetch++;
            bool shouldUpdateAppList;
            {
                QReadLocker lock(&m_Computer->lock);
                shouldUpdateAppList = m_Computer->state == NvComputer::CS_ONLINE &&
                        m_Computer->pairState == NvComputer::PS_PAIRED &&
                        (m_Computer->appList.isEmpty() || pollsSinceLastAppListFetch >= POLLS_PER_APPLIST_FETCH);
            }
            if (shouldUpdateAppList) {
                // Notify prior to the app list poll since it may take a while, and we don't
                // want to delay onlining of a machine, especially if we already have a cached list.
                if (stateChanged) {
                    emit computerStateChanged(m_Computer);
                    stateChanged = false;
                }

                if (updateAppList(&nam, stateChanged)) {
                    pollsSinceLastAppListFetch = 0;
                }
            }

            if (stateChanged) {
                // Tell anyone listening that we've changed state
                emit computerStateChanged(m_Computer);
            }

            // Wait a bit to poll again, but do it in 100 ms chunks
            // so we can be interrupted reasonably quickly.
            // FIXME: QWaitCondition would be better.
            for (int i = 0; i < 30 && !isInterruptionRequested(); i++) {
                QThread::msleep(100);
            }
        }
    }

signals:
   void computerStateChanged(QSharedPointer<NvComputer> computer);

private:
    ComputerManager* m_ComputerManager;
    QSharedPointer<NvComputer> m_Computer;
};

QMap<QString, QSharedPointer<NvComputer>> ComputerManager::loadSavedHosts()
{
    QSettings settings;
    QMap<QString, QSharedPointer<NvComputer>> savedHosts;

    // If there's a hosts backup copy, we must have failed to commit
    // a previous update before exiting. Restore the backup now.
    int hosts = settings.beginReadArray(SER_HOSTS_BACKUP);
    if (hosts == 0) {
        // If there's no host backup, read from the primary location.
        settings.endArray();
        hosts = settings.beginReadArray(SER_HOSTS);
    }

    // Inflate our hosts from QSettings
    for (int i = 0; i < hosts; i++) {
        settings.setArrayIndex(i);
        QSharedPointer<NvComputer> computer = QSharedPointer<NvComputer>::create(settings);
        savedHosts[computer->uuid] = computer;
    }
    settings.endArray();
    return savedHosts;
}

ComputerManager::ComputerManager(StreamingPreferences* prefs)
    : m_Prefs(prefs),
      m_PollingRef(0),
      m_MdnsBrowser(nullptr),
      m_CompatFetcher(nullptr),
      m_NeedsDelayedFlush(false),
      m_NextPairingAttemptId(0)
{
    m_KnownHosts = loadSavedHosts();

    // Collect already-claimed server IDs before migrating any legacy hosts offline,
    // since legacy UUIDs can sort before already-migrated entries.
    QSet<QString> claimedServerIds;
    for (const QSharedPointer<NvComputer>& computer : std::as_const(m_KnownHosts)) {
        if (!computer->serverId.isEmpty()) {
            claimedServerIds.insert(computer->serverId);
        }
    }

    bool migratedAnyOffline = false;
    for (const QSharedPointer<NvComputer>& computer : std::as_const(m_KnownHosts)) {
        if (computer->serverId.isEmpty() && !computer->serverCert.isNull()) {
            // Eagerly migrate single self-signed pinned certificates offline.
            // CA-issued certificates and unpaired hosts will be migrated lazily when next online.
            QByteArray certPem = computer->serverCert.toPem();
            PSERVER_IDENTITY rawId = nullptr;
            int idStatus = LiComputeServerIdentityFromCert(certPem.constData(), nullptr, 0, &rawId);
            QScopedPointer<SERVER_IDENTITY, ServerIdentityDeleter> id(rawId);
            if (idStatus == LI_SID_OK && id && id->serverId != nullptr) {
                QString computedId = QString::fromUtf8(id->serverId);
                if (!claimedServerIds.contains(computedId)) {
                    computer->serverId = computedId;
                    claimedServerIds.insert(computedId);
                    migratedAnyOffline = true;
                    qInfo() << "Migrated host" << computer->name << "offline to server ID" << computedId;
                }
                else {
                    qWarning() << "Skipping duplicate offline migration for" << computer->name
                               << "with server ID" << computedId;
                }
            }
        }

        m_LastSerializedHosts[computer->uuid] = *computer;
    }

    // Fetch latest compatibility data asynchronously
    m_CompatFetcher.start();

    // Start the delayed flush thread to handle saveHosts() calls
    m_DelayedFlushThread = new DelayedFlushThread(this);
    m_DelayedFlushThread->start();

    if (migratedAnyOffline) {
        saveHosts();
    }

    // To quit in a timely manner, we must block additional requests
    // after we receive the aboutToQuit() signal. This is necessary
    // because NvHTTP uses aboutToQuit() to abort requests in progress
    // while quitting, however this is a one time signal - additional
    // requests would not be aborted and block termination.
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &ComputerManager::handleAboutToQuit);
}

ComputerManager::~ComputerManager()
{
    // Stop the delayed flush thread before acquiring the lock in write mode
    // to avoid deadlocking with a flush that needs the lock in read mode.
    {
        // Acquire the delayed flush mutex before requesting interruption and
        // waking the thread so we cannot race with its predicate check and wait().
        {
            QMutexLocker locker(&m_DelayedFlushMutex);
            m_DelayedFlushThread->requestInterruption();
            m_DelayedFlushCondition.wakeOne();
        }

        // Wait for it to terminate (and finish any pending flush)
        m_DelayedFlushThread->wait();
        delete m_DelayedFlushThread;

        // Delayed flushes should have completed by now
        Q_ASSERT(!m_NeedsDelayedFlush);
    }

    QMap<QString, ComputerPollingEntry*> pollEntries;
    {
        QWriteLocker lock(&m_Lock);

        // Prevent any new polling threads from starting during teardown
        m_PollingRef = 0;

        // Delete machines that haven't been resolved yet
        while (!m_PendingResolution.isEmpty()) {
            MdnsPendingComputer* computer = m_PendingResolution.first();
            delete computer;
            m_PendingResolution.removeFirst();
        }

        // Delete the browser to stop discovery
        delete m_MdnsBrowser;
        m_MdnsBrowser = nullptr;

        // Detach and interrupt polling entries under m_Lock, then release m_Lock
        // before deleting them (which calls QThread::wait()) so polling threads
        // that acquire m_Lock cannot deadlock with teardown.
        pollEntries.swap(m_PollEntries);
        for (ComputerPollingEntry* entry : std::as_const(pollEntries)) {
            entry->interrupt();
        }

        // Release our references to NvComputer objects now so any in-flight
        // migration bails out promptly once m_Lock is released.
        m_KnownHosts.clear();
    }

    // Delete all polling entries (and wait for associated threads to exit) outside m_Lock
    for (ComputerPollingEntry* entry : std::as_const(pollEntries)) {
        delete entry;
    }
}

void DelayedFlushThread::run() {
    for (;;) {
        // Wait for a delayed flush request or an interruption
        {
            QMutexLocker locker(&m_ComputerManager->m_DelayedFlushMutex);

            while (!QThread::currentThread()->isInterruptionRequested() && !m_ComputerManager->m_NeedsDelayedFlush) {
                m_ComputerManager->m_DelayedFlushCondition.wait(&m_ComputerManager->m_DelayedFlushMutex);
            }

            // Bail without flushing if we woke up for an interruption alone.
            // If we have both an interruption and a flush request, do the flush.
            if (!m_ComputerManager->m_NeedsDelayedFlush) {
                Q_ASSERT(QThread::currentThread()->isInterruptionRequested());
                break;
            }

            // Reset the delayed flush flag to ensure any racing saveHosts() call will set it again
            m_ComputerManager->m_NeedsDelayedFlush = false;

            // Update the last serialized hosts map under the delayed flush mutex
            m_ComputerManager->m_LastSerializedHosts.clear();
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                for (const QSharedPointer<NvComputer>& computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    // Copy the current state of the NvComputer to allow us to check later if we need
                    // to serialize it again when attribute updates occur.
                    QReadLocker computerLock(&computer->lock);
                    m_ComputerManager->m_LastSerializedHosts[computer->uuid] = *computer;
                }
            }
        }

        // Perform the flush
        {
            QSettings settings;

            // First, write to the backup location
            settings.beginWriteArray(SER_HOSTS_BACKUP);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const QSharedPointer<NvComputer>& computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, false);
                }
            }
            settings.endArray();

            // Next, write to the primary location
            settings.remove(SER_HOSTS);
            settings.beginWriteArray(SER_HOSTS);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const QSharedPointer<NvComputer>& computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, true);
                }
            }
            settings.endArray();

            // Finally, delete the backup copy
            settings.remove(SER_HOSTS_BACKUP);
        }
    }
}

void ComputerManager::saveHosts()
{
    Q_ASSERT(m_DelayedFlushThread != nullptr && m_DelayedFlushThread->isRunning());

    // Punt to a worker thread because QSettings on macOS can take ages (> 500 ms)
    // to persist our host list to disk (especially when a host has a bunch of apps).
    QMutexLocker locker(&m_DelayedFlushMutex);
    m_NeedsDelayedFlush = true;
    m_DelayedFlushCondition.wakeOne();
}

QHostAddress ComputerManager::getBestGlobalAddressV6(QVector<QHostAddress> &addresses)
{
    for (const QHostAddress& address : addresses) {
        if (address.protocol() == QAbstractSocket::IPv6Protocol) {
            if (address.isInSubnet(QHostAddress("fe80::"), 10)) {
                // Link-local
                continue;
            }

            if (address.isInSubnet(QHostAddress("fec0::"), 10)) {
                qInfo() << "Ignoring site-local address:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("fc00::"), 7)) {
                qInfo() << "Ignoring ULA:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("2002::"), 16)) {
                qInfo() << "Ignoring 6to4 address:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("2001::"), 32)) {
                qInfo() << "Ignoring Teredo address:" << address;
                continue;
            }

            return address;
        }
    }

    return QHostAddress();
}

void ComputerManager::startPolling()
{
    QWriteLocker lock(&m_Lock);

    if (++m_PollingRef > 1) {
        return;
    }

    if (m_Prefs->enableMdns) {
        // Start an MDNS query for GameStream hosts
        m_MdnsServer.reset(new QMdnsEngine::Server());
        m_MdnsBrowser = new QMdnsEngine::Browser(m_MdnsServer.data(), "_nvstream._tcp.local.");
        connect(m_MdnsBrowser, &QMdnsEngine::Browser::serviceAdded,
                this, [this](const QMdnsEngine::Service& service) {
            qInfo() << "Discovered mDNS host:" << service.hostname();

            MdnsPendingComputer* pendingComputer = new MdnsPendingComputer(m_MdnsServer, service);
            connect(pendingComputer, &MdnsPendingComputer::resolvedHost,
                    this, &ComputerManager::handleMdnsServiceResolved);
            m_PendingResolution.append(pendingComputer);
        });
    }
    else {
        qWarning() << "mDNS is disabled by user preference";
    }

    // Start polling threads for each known host
    QMapIterator<QString, QSharedPointer<NvComputer>> i(m_KnownHosts);
    while (i.hasNext()) {
        i.next();
        startPollingComputer(i.value());
    }
}

// Must hold m_Lock for write
void ComputerManager::startPollingComputer(QSharedPointer<NvComputer> computer)
{
    if (m_PollingRef == 0) {
        return;
    }

    ComputerPollingEntry* pollingEntry;

    if (!m_PollEntries.contains(computer->uuid)) {
        pollingEntry = m_PollEntries[computer->uuid] = new ComputerPollingEntry();
    }
    else {
        pollingEntry = m_PollEntries[computer->uuid];
    }

    if (!pollingEntry->isActive()) {
        PcMonitorThread* thread = new PcMonitorThread(this, computer);
        connect(thread, &PcMonitorThread::computerStateChanged,
                this, &ComputerManager::handleComputerStateChanged);
        pollingEntry->setActiveThread(thread);
        thread->start();
    }
}

// Must hold m_Lock for read or write
QSharedPointer<NvComputer> ComputerManager::findHostByServerIdLocked(const QString& serverId) const
{
    if (serverId.isEmpty()) {
        return QSharedPointer<NvComputer>();
    }

    for (const QSharedPointer<NvComputer>& computer : std::as_const(m_KnownHosts)) {
        QReadLocker computerLock(&computer->lock);
        if (computer->serverId == serverId) {
            return computer;
        }
    }

    return QSharedPointer<NvComputer>();
}

// Must hold m_Lock for read or write
QSharedPointer<NvComputer> ComputerManager::findMatchingLegacyHostLocked(const QString& legacyUuid,
                                                                         const NvAddress& address,
                                                                         uint16_t httpsPort,
                                                                         const QString& verifiedServerId) const
{
    if (legacyUuid.isEmpty()) {
        return QSharedPointer<NvComputer>();
    }

    QSharedPointer<NvComputer> candidate = m_KnownHosts.value(legacyUuid);
    if (!candidate) {
        return QSharedPointer<NvComputer>();
    }

    QReadLocker computerLock(&candidate->lock);
    if (!candidate->serverId.isEmpty()) {
        return QSharedPointer<NvComputer>();
    }
    if (!legacyPairedCertMatchesIdentity(candidate->serverCert, address, httpsPort, verifiedServerId)) {
        return QSharedPointer<NvComputer>();
    }

    return candidate;
}

void ComputerManager::handleMdnsServiceResolved(MdnsPendingComputer* computer,
                                                QVector<QHostAddress>& addresses)
{
    QHostAddress v6Global = getBestGlobalAddressV6(addresses);
    bool added = false;

    // Add the host using the IPv4 address
    for (const QHostAddress& address : std::as_const(addresses)) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol) {
            // NB: We don't just call addNewHost() here with v6Global because the IPv6
            // address may not be reachable (if the user hasn't installed the IPv6 helper yet
            // or if this host lacks outbound IPv6 capability). We want to add IPv6 even if
            // it's not currently reachable.
            addNewHost(NvAddress(address, computer->port()),
                       true, computer->hostname(),
                       NvAddress(v6Global, computer->port()));
            added = true;
            break;
        }
    }

    if (!added) {
        // If we get here, there wasn't an IPv4 address so we'll do it v6-only
        for (const QHostAddress& address : std::as_const(addresses)) {
            if (address.protocol() == QAbstractSocket::IPv6Protocol) {
                // Use a link-local or site-local address for the "local address"
                if (address.isInSubnet(QHostAddress("fe80::"), 10) ||
                        address.isInSubnet(QHostAddress("fec0::"), 10) ||
                        address.isInSubnet(QHostAddress("fc00::"), 7)) {
                    addNewHost(NvAddress(address, computer->port()),
                               true, computer->hostname(),
                               NvAddress(v6Global, computer->port()));
                    break;
                }
            }
        }
    }

    m_PendingResolution.removeOne(computer);
    computer->deleteLater();
}

void ComputerManager::saveHost(QSharedPointer<NvComputer> computer)
{
    // If no serializable properties changed, don't bother saving hosts
    QMutexLocker lock(&m_DelayedFlushMutex);
    QReadLocker computerLock(&computer->lock);
    if (!m_LastSerializedHosts.value(computer->uuid).isEqualSerialized(*computer)) {
        // Queue a request for a delayed flush to QSettings outside of the lock
        computerLock.unlock();
        lock.unlock();
        saveHosts();
    }
}

void ComputerManager::handleComputerStateChanged(QSharedPointer<NvComputer> computer)
{
    // Ignore stale queued signals for hosts that have already been deleted
    {
        QReadLocker lock(&m_Lock);
        if (m_KnownHosts.value(computer->uuid) != computer) {
            return;
        }
    }

    emit computerStateChanged(computer);

    // Save updates to this host
    saveHost(computer);
}

void ComputerManager::handleQuitAppCompleted(QSharedPointer<NvComputer> computer, QString error)
{
    if (error.isEmpty()) {
        handleComputerStateChanged(computer);
    }

    emit quitAppCompleted(error.isEmpty() ? QVariant() : error);
}

void ComputerManager::handlePairingCompleted(QSharedPointer<NvComputer> computer, QString error, quint64 attemptId)
{
    // Ignore stale queued signals for hosts that have already been deleted
    {
        QReadLocker lock(&m_Lock);
        if (m_KnownHosts.value(computer->uuid) != computer) {
            return;
        }
    }

    if (error.isEmpty()) {
        // Persist the newly pinned server certificate for this host
        saveHost(computer);
    }

    // Ignore completions from superseded pairing attempts for this host
    if (m_ActivePairingAttempts.value(computer->uuid) != attemptId) {
        return;
    }
    m_ActivePairingAttempts.remove(computer->uuid);

    emit pairingCompleted(computer, error);
}

QVector<QSharedPointer<NvComputer>> ComputerManager::getComputers()
{
    QReadLocker lock(&m_Lock);

    // Return a sorted host list
    auto hosts = QVector<QSharedPointer<NvComputer>>::fromList(m_KnownHosts.values());
    std::stable_sort(hosts.begin(), hosts.end(), [](const QSharedPointer<NvComputer>& host1, const QSharedPointer<NvComputer>& host2) {
        return host1->name.toLower() < host2->name.toLower();
    });
    return hosts;
}

class DeferredHostDeletionTask : public QRunnable
{
public:
    DeferredHostDeletionTask(ComputerPollingEntry* pollingEntry)
        : m_PollingEntry(pollingEntry) {}

    void run()
    {
        // Wait for all polling threads to stop and clean up the polling entry.
        delete m_PollingEntry;
    }

private:
    ComputerPollingEntry* m_PollingEntry;
};

void ComputerManager::deleteHost(QSharedPointer<NvComputer> computer)
{
    ComputerPollingEntry* pollingEntry;

    // Remove the host from our maps synchronously so models and background
    // lookups can no longer observe it while deferred cleanup is running.
    {
        QWriteLocker lock(&m_Lock);
        if (m_KnownHosts.value(computer->uuid) != computer) {
            return;
        }

        pollingEntry = m_PollEntries.take(computer->uuid);
        m_KnownHosts.remove(computer->uuid);
        computer->markDeleted();
    }

    // Interrupt polling synchronously so the polling thread stops immediately
    // even if deferred deletion is delayed or aboutToQuit() fires first.
    if (pollingEntry != nullptr) {
        pollingEntry->interrupt();
    }

    m_ActivePairingAttempts.remove(computer->uuid);

    // Delete cached box art synchronously so a rapid re-add of the same host
    // cannot race with deferred cache removal.
    BoxArtManager::deleteBoxArt(computer);

    // Persist the new host list with this computer deleted
    saveHosts();

    // Punt to a worker thread to avoid stalling the
    // UI while waiting for the polling thread to die
    if (pollingEntry != nullptr) {
        QThreadPool::globalInstance()->start(new DeferredHostDeletionTask(pollingEntry));
    }
}

void ComputerManager::renameHost(QSharedPointer<NvComputer> computer, QString name)
{
    {
        QWriteLocker lock(&computer->lock);

        computer->name = name;
        computer->hasCustomName = true;
    }

    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::clientSideAttributeUpdated(QSharedPointer<NvComputer> computer)
{
    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::handleAboutToQuit()
{
    QReadLocker lock(&m_Lock);

    // Interrupt polling threads immediately, so they
    // avoid making additional requests while quitting
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

class PendingPairingTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingPairingTask(ComputerManager* computerManager, QSharedPointer<NvComputer> computer, QString pin, quint64 attemptId)
        : m_Computer(computer),
          m_Pin(pin),
          m_AttemptId(attemptId)
    {
        connect(this, &PendingPairingTask::pairingCompleted,
                computerManager, &ComputerManager::handlePairingCompleted);
    }

signals:
    void pairingCompleted(QSharedPointer<NvComputer> computer, QString error, quint64 attemptId);

private:
    void run()
    {
        NvPairingManager pairingManager(m_Computer.data());

        QString appVersion;
        {
            QReadLocker lock(&m_Computer->lock);
            appVersion = m_Computer->appVersion;
        }

        try {
           QSslCertificate serverCert;
           NvPairingManager::PairState result = pairingManager.pair(appVersion, m_Pin, serverCert);
           switch (result)
           {
           case NvPairingManager::PairState::PIN_WRONG:
               emit pairingCompleted(m_Computer, tr("The PIN from the PC didn't match. Please try again."), m_AttemptId);
               break;
           case NvPairingManager::PairState::FAILED:
           {
               int currentGameId;
               {
                   QReadLocker lock(&m_Computer->lock);
                   currentGameId = m_Computer->currentGameId;
               }
               if (currentGameId != 0) {
                   emit pairingCompleted(m_Computer, tr("You cannot pair while a previous session is still running on the host PC. Quit any running games or reboot the host PC, then try pairing again."), m_AttemptId);
               }
               else {
                   emit pairingCompleted(m_Computer, tr("Pairing failed. Please try again."), m_AttemptId);
               }
               break;
           }
           case NvPairingManager::PairState::ALREADY_IN_PROGRESS:
               emit pairingCompleted(m_Computer, tr("Another pairing attempt is already in progress."), m_AttemptId);
               break;
           case NvPairingManager::PairState::PAIRED:
           {
               {
                   QWriteLocker lock(&m_Computer->lock);
                   m_Computer->serverCert = m_Computer->isCaTrustedIdentity() ? QSslCertificate() : serverCert;
               }
               emit pairingCompleted(m_Computer, nullptr, m_AttemptId);
               break;
           }
           }
        } catch (const GfeHttpResponseException& e) {
            emit pairingCompleted(m_Computer, tr("GeForce Experience returned error: %1").arg(e.toQString()), m_AttemptId);
        } catch (const QtNetworkReplyException& e) {
            emit pairingCompleted(m_Computer, e.toQString(), m_AttemptId);
        }
    }

    QSharedPointer<NvComputer> m_Computer;
    QString m_Pin;
    quint64 m_AttemptId;
};

void ComputerManager::pairHost(QSharedPointer<NvComputer> computer, QString pin)
{
    quint64 attemptId = ++m_NextPairingAttemptId;
    m_ActivePairingAttempts[computer->uuid] = attemptId;

    // Punt to a worker thread to avoid stalling the
    // UI while waiting for pairing to complete
    PendingPairingTask* pairing = new PendingPairingTask(this, computer, pin, attemptId);
    QThreadPool::globalInstance()->start(pairing);
}

class PendingQuitTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingQuitTask(ComputerManager* computerManager, QSharedPointer<NvComputer> computer)
        : m_Computer(computer)
    {
        connect(this, &PendingQuitTask::quitAppCompleted,
                computerManager, &ComputerManager::handleQuitAppCompleted);
    }

signals:
    void quitAppCompleted(QSharedPointer<NvComputer> computer, QString error);

private:
    void run()
    {
        NvHTTP http(m_Computer.data());

        try {
            int currentGameId;
            {
                QReadLocker lock(&m_Computer->lock);
                currentGameId = m_Computer->currentGameId;
            }

            if (currentGameId != 0) {
                http.quitApp();

                QWriteLocker lock(&m_Computer->lock);
                m_Computer->currentGameId = 0;
            }

            emit quitAppCompleted(m_Computer, QString());
        } catch (const GfeHttpResponseException& e) {
            if (e.getStatusCode() == 599) {
                // 599 is a special code we make a custom message for
                emit quitAppCompleted(m_Computer, tr("The running game wasn't started by this PC. "
                                                     "You must quit the game on the host PC manually or use the device that originally started the game."));
            }
            else {
                emit quitAppCompleted(m_Computer, e.toQString());
            }
        } catch (const QtNetworkReplyException& e) {
            emit quitAppCompleted(m_Computer, e.toQString());
        }
    }

    QSharedPointer<NvComputer> m_Computer;
};

void ComputerManager::quitRunningApp(QSharedPointer<NvComputer> computer)
{
    PendingQuitTask* quit = new PendingQuitTask(this, computer);
    QThreadPool::globalInstance()->start(quit);
}

void ComputerManager::stopPollingAsync()
{
    QWriteLocker lock(&m_Lock);

    Q_ASSERT(m_PollingRef > 0);
    if (--m_PollingRef > 0) {
        return;
    }

    // Delete machines that haven't been resolved yet
    while (!m_PendingResolution.isEmpty()) {
        MdnsPendingComputer* computer = m_PendingResolution.first();
        computer->deleteLater();
        m_PendingResolution.removeFirst();
    }

    // Delete the browser and server to stop discovery and refresh polling
    delete m_MdnsBrowser;
    m_MdnsBrowser = nullptr;
    m_MdnsServer.reset();

    // Interrupt all threads, but don't wait for them to terminate
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

void ComputerManager::addNewHostManually(QString address)
{
    QUrl url = QUrl::fromUserInput("moonlight://" + address);
    if (url.isValid() && !url.host().isEmpty() && url.scheme() == "moonlight") {
        // If there wasn't a port specified, use the default
        addNewHost(NvAddress(url.host(), url.port(DEFAULT_HTTP_PORT)), false);
    }
    else if (QHostAddress(address).protocol() == QAbstractSocket::IPv6Protocol) {
        // The user specified an IPv6 literal without URL escaping, so use the default port
        addNewHost(NvAddress(address, DEFAULT_HTTP_PORT), false);
    }
    else {
        emit computerAddCompleted(false, false);
    }
}

class PendingAddTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingAddTask(ComputerManager* computerManager, QString name, NvAddress address, NvAddress mdnsIpv6Address, bool mdns)
        : m_ComputerManager(computerManager),
          m_Name(name),
          m_Address(address),
          m_MdnsIpv6Address(mdnsIpv6Address),
          m_Mdns(mdns),
          m_AboutToQuit(false)
    {
        connect(this, &PendingAddTask::computerAddCompleted,
                computerManager, &ComputerManager::computerAddCompleted);
        connect(this, &PendingAddTask::computerStateChanged,
                computerManager, &ComputerManager::handleComputerStateChanged);
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                this, &PendingAddTask::handleAboutToQuit);
    }

signals:
    void computerAddCompleted(QVariant success, QVariant detectedPortBlocking);

    void computerStateChanged(QSharedPointer<NvComputer> computer);

private:
    void handleAboutToQuit()
    {
        m_AboutToQuit = true;
    }

    QString fetchServerInfo(NvHTTP& http)
    {
        QString serverInfo;

        // Do nothing if we're quitting
        if (m_AboutToQuit) {
            return QString();
        }

        try {
            // There's a race condition between GameStream servers reporting presence over
            // mDNS and the HTTPS server being ready to respond to our queries. To work
            // around this issue, we will issue the request again after a few seconds if
            // we see a ServiceUnavailableError error.
            try {
                serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
            } catch (const QtNetworkReplyException& e) {
                if (e.getError() == QNetworkReply::ServiceUnavailableError) {
                    qWarning() << "Retrying request in 5 seconds after ServiceUnavailableError";
                    QThread::sleep(5);
                    serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
                    qInfo() << "Retry successful";
                }
                else {
                    // Rethrow other errors
                    throw e;
                }
            }
            return serverInfo;
        } catch (...) {
            if (!m_Mdns) {
                unsigned int portTestResult;

                if (m_ComputerManager->m_Prefs->detectNetworkBlocking) {
                    // We failed to connect to the specified PC. Let's test to make sure this network
                    // isn't blocking Moonlight, so we can tell the user about it.
                    portTestResult = LiTestClientConnectivity("qt.conntest.moonlight-stream.org", 443,
                                                              ML_PORT_FLAG_TCP_47984 | ML_PORT_FLAG_TCP_47989);
                }
                else {
                    portTestResult = 0;
                }

                emit computerAddCompleted(false, portTestResult != 0 && portTestResult != ML_TEST_RESULT_INCONCLUSIVE);
            }
            return QString();
        }
    }

    void run()
    {
        // Use the placeholder UID for the initial poll, then we'll switch to the real one if it's not GFE
        NvHTTP http(m_Address, 0, QSslCertificate(), false);

        if (m_Mdns) {
            if (m_MdnsIpv6Address.isNull()) {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString();
            }
            else {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString()
                        << "and IPv6 address" << m_MdnsIpv6Address.toString();
            }
        }
        else {
            qInfo() << "Processing new PC at" << m_Address.toString() << "from user";
        }

        // Perform initial serverinfo fetch over HTTP to discover HttpsPort and basic metadata
        QString serverInfo = fetchServerInfo(http);
        if (serverInfo.isEmpty() && !m_MdnsIpv6Address.isNull()) {
            // Retry using the global IPv6 address if the IPv4 or link-local IPv6 address fails
            http.setAddress(m_MdnsIpv6Address);
            serverInfo = fetchServerInfo(http);
        }
        if (serverInfo.isEmpty()) {
            return;
        }

        // Fetch and verify the cryptographic server identity over TLS on HttpsPort
        uint16_t verifiedHttpsPort = http.httpsPort();
        Q_ASSERT(verifiedHttpsPort != 0);
        VerifiedServerIdentity verified = fetchVerifiedServerIdentity(http.address(),
                                                                      verifiedHttpsPort,
                                                                      IDENTITY_ADD_TIMEOUT_MS);
        if (!verified.valid) {
            qWarning() << "Failed to verify server identity for" << http.address().toString()
                       << "HTTPS port" << verifiedHttpsPort << "(status" << verified.status << ")";
            if (!m_Mdns) {
                unsigned int portTestResult = 0;
                if (verified.status == LI_SID_CONNECT_FAILED && m_ComputerManager->m_Prefs->detectNetworkBlocking) {
                    portTestResult = LiTestClientConnectivity("qt.conntest.moonlight-stream.org", 443,
                                                              ML_PORT_FLAG_TCP_47984 | ML_PORT_FLAG_TCP_47989);
                }
                emit computerAddCompleted(false, portTestResult != 0 && portTestResult != ML_TEST_RESULT_INCONCLUSIVE);
            }
            return;
        }

        // Create initial newComputer using HTTP serverinfo and the verified identity
        QSharedPointer<NvComputer> newComputer = QSharedPointer<NvComputer>::create(http, serverInfo);
        newComputer->uuid = verified.serverId;
        newComputer->serverId = verified.serverId;
        http.setTrueUid(!newComputer->isNvidiaServerSoftware);

        bool isCaTrusted = NvComputer::isCaTrustedServerId(verified.serverId);

        // Check if we already know this host (or an unmigrated legacy entry for it)
        bool needsHttpsServerInfo = isCaTrusted;
        QSslCertificate checkedServerCert;
        {
            QReadLocker lock(&m_ComputerManager->m_Lock);
            QSharedPointer<NvComputer> existingComputer = m_ComputerManager->findHostByServerIdLocked(verified.serverId);
            if (!existingComputer) {
                existingComputer = m_ComputerManager->findMatchingLegacyHostLocked(newComputer->legacyUniqueId,
                                                                                   http.address(),
                                                                                   verifiedHttpsPort,
                                                                                   verified.serverId);
            }

            if (existingComputer) {
                if (isCaTrusted) {
                    http.setPreferHttps(true);
                    http.setServerCert(QSslCertificate());
                    needsHttpsServerInfo = true;
                }
                else {
                    QReadLocker computerLock(&existingComputer->lock);
                    if (!existingComputer->serverCert.isNull()) {
                        checkedServerCert = existingComputer->serverCert;
                        http.setPreferHttps(false);
                        http.setServerCert(checkedServerCert);
                        needsHttpsServerInfo = true;
                    }
                }
            }
            else if (isCaTrusted) {
                http.setPreferHttps(true);
                http.setServerCert(QSslCertificate());
            }
        }

        // Fetch serverinfo again over HTTPS to verify pairing state (and confirm GameStream HTTPS endpoint for CA hosts)
        if (needsHttpsServerInfo) {
            Q_ASSERT(http.httpsPort() != 0);
            serverInfo = fetchServerInfo(http);
            if (serverInfo.isEmpty()) {
                return;
            }

            NvComputer httpsComputer(http, serverInfo);
            if (httpsComputer.legacyUniqueId != newComputer->legacyUniqueId) {
                qWarning() << "HTTPS serverinfo uniqueid mismatch:" << httpsComputer.legacyUniqueId << "!=" << newComputer->legacyUniqueId;
                if (!m_Mdns) {
                    emit computerAddCompleted(false, false);
                }
                return;
            }
            if (isCaTrusted && httpsComputer.activeHttpsPort != verifiedHttpsPort) {
                qWarning() << "HTTPS serverinfo reported unexpected HttpsPort" << httpsComputer.activeHttpsPort
                           << "for CA-trusted host" << http.address().toString()
                           << "(expected" << verifiedHttpsPort << ")";
                if (!m_Mdns) {
                    emit computerAddCompleted(false, false);
                }
                return;
            }
            httpsComputer.uuid = verified.serverId;
            httpsComputer.serverId = verified.serverId;
            newComputer->update(httpsComputer);
        }

        // Update addresses depending on the context
        if (m_Mdns) {
            // Only update local address if we actually reached the PC via this address.
            // If we reached it via the IPv6 address after the local address failed,
            // don't store the non-working local address.
            if (http.address() == m_Address) {
                newComputer->localAddress = m_Address;
            }

            // Get the WAN IP address using STUN if we're on mDNS over IPv4
            if (QHostAddress(newComputer->localAddress.address()).protocol() == QAbstractSocket::IPv4Protocol) {
                quint32 addr;
                int err = LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &addr);
                if (err == 0) {
                    newComputer->setRemoteAddress(QHostAddress(qFromBigEndian(addr)));
                }
                else {
                    qWarning() << "STUN failed to get WAN address:" << err;
                }
            }

            if (!m_MdnsIpv6Address.isNull()) {
                Q_ASSERT(QHostAddress(m_MdnsIpv6Address.address()).protocol() == QAbstractSocket::IPv6Protocol);
                newComputer->ipv6Address = m_MdnsIpv6Address;
            }
        }
        else {
            newComputer->manualAddress = m_Address;
        }

        QHostAddress hostAddress(m_Address.address());
        bool addressIsSiteLocalV4 =
                hostAddress.isInSubnet(QHostAddress("10.0.0.0"), 8) ||
                hostAddress.isInSubnet(QHostAddress("172.16.0.0"), 12) ||
                hostAddress.isInSubnet(QHostAddress("192.168.0.0"), 16);

        while (true) {
            QSslCertificate certToVerify;

            // Check if this PC already exists using opportunistic read lock.
            // Only an already-migrated match (found by serverId) can be updated under
            // a read lock; both inserting a new host and migrating an unmigrated legacy
            // host require the write lock on m_Lock to serialize serverId ownership.
            m_ComputerManager->m_Lock.lockForRead();
            QSharedPointer<NvComputer> existingComputer = m_ComputerManager->findHostByServerIdLocked(verified.serverId);

            // If it doesn't already exist under verified.serverId, convert to a write lock
            // in preparation for either migrating a legacy entry or inserting a new host.
            //
            // NB: ComputerManager's lock protects the host map and serverId ownership transitions.
            // Individual host fields are protected by their own locks.
            if (!existingComputer) {
                m_ComputerManager->m_Lock.unlock();
                m_ComputerManager->m_Lock.lockForWrite();

                // Since we had to unlock to lock for write, someone could have raced and added
                // or migrated this PC before us. Check by serverId first, then legacy match.
                existingComputer = m_ComputerManager->findHostByServerIdLocked(verified.serverId);
                if (!existingComputer) {
                    existingComputer = m_ComputerManager->findMatchingLegacyHostLocked(newComputer->legacyUniqueId,
                                                                                       http.address(),
                                                                                       verifiedHttpsPort,
                                                                                       verified.serverId);
                }
            }

            if (existingComputer) {
                if (!isCaTrusted) {
                    QReadLocker computerLock(&existingComputer->lock);
                    if (!existingComputer->serverCert.isNull() && existingComputer->serverCert != checkedServerCert) {
                        // Host acquired a pinned cert after our initial check; verify over HTTPS
                        // before merging so we don't overwrite pairState with HTTP-only state.
                        certToVerify = existingComputer->serverCert;
                    }
                }

                if (certToVerify.isNull()) {
                    // Fold it into the existing PC
                    bool changed = existingComputer->update(*newComputer);

                    // Drop the lock before notifying
                    m_ComputerManager->m_Lock.unlock();

                    // For non-mDNS clients, let them know it succeeded
                    if (!m_Mdns) {
                        emit computerAddCompleted(true, false);
                    }

                    // Tell our client if something changed
                    if (changed) {
                        {
                            QReadLocker computerLock(&existingComputer->lock);
                            qInfo() << existingComputer->name << "is now at" << existingComputer->activeAddress.toString();
                        }
                        emit computerStateChanged(existingComputer);
                    }
                    break;
                }

                // Drop the lock before performing HTTPS re-verification
                m_ComputerManager->m_Lock.unlock();
            }
            else {
                // Store this in our active sets
                m_ComputerManager->m_KnownHosts[newComputer->uuid] = newComputer;

                // Start polling if enabled (write lock required)
                m_ComputerManager->startPollingComputer(newComputer);

                // Drop the lock before notifying
                m_ComputerManager->m_Lock.unlock();

                // If this wasn't added via mDNS but it is a RFC 1918 IPv4 address and not a VPN,
                // go ahead and do the STUN request now to populate an external address.
                if (!m_Mdns && addressIsSiteLocalV4 && newComputer->getActiveAddressReachability() != NvComputer::RI_VPN) {
                    quint32 addr;
                    int err = LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &addr);
                    if (err == 0) {
                        newComputer->setRemoteAddress(QHostAddress(qFromBigEndian(addr)));
                    }
                    else {
                        qWarning() << "STUN failed to get WAN address:" << err;
                    }
                }

                // For non-mDNS clients, let them know it succeeded
                if (!m_Mdns) {
                    emit computerAddCompleted(true, false);
                }

                // Tell our client about this new PC
                emit computerStateChanged(newComputer);
                break;
            }

            checkedServerCert = certToVerify;
            http.setPreferHttps(false);
            http.setServerCert(checkedServerCert);
            serverInfo = fetchServerInfo(http);
            if (serverInfo.isEmpty()) {
                return;
            }

            NvComputer httpsComputer(http, serverInfo);
            if (httpsComputer.legacyUniqueId != newComputer->legacyUniqueId) {
                qWarning() << "HTTPS serverinfo uniqueid mismatch:" << httpsComputer.legacyUniqueId << "!=" << newComputer->legacyUniqueId;
                if (!m_Mdns) {
                    emit computerAddCompleted(false, false);
                }
                return;
            }
            httpsComputer.uuid = verified.serverId;
            httpsComputer.serverId = verified.serverId;
            newComputer->update(httpsComputer);
        }
    }

    ComputerManager* m_ComputerManager;
    QString m_Name;
    NvAddress m_Address;
    NvAddress m_MdnsIpv6Address;
    bool m_Mdns;
    bool m_AboutToQuit;
};

void ComputerManager::addNewHost(NvAddress address, bool mdns, QString name, NvAddress mdnsIpv6Address)
{
    // Punt to a worker thread to avoid stalling the
    // UI while waiting for serverinfo query to complete
    PendingAddTask* addTask = new PendingAddTask(this, name, address, mdnsIpv6Address, mdns);
    QThreadPool::globalInstance()->start(addTask);
}

QString ComputerManager::generatePinString()
{
    char* pin = LiGeneratePairingPin();
    if (pin == nullptr) {
        return {};
    }

    QString pinStr = QString::fromUtf8(pin);
    LiFreePairingPin(pin);
    return pinStr;
}

#include "computermanager.moc"
