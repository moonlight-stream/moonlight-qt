#pragma once

#include "nvhttp.h"
#include "nvaddress.h"

#include <QAtomicInt>
#include <QMetaType>
#include <QReadWriteLock>
#include <QSettings>
#include <QSharedPointer>
#include <QVector>

class CopySafeReadWriteLock : public QReadWriteLock
{
public:
    CopySafeReadWriteLock() = default;

    // Don't actually copy the QReadWriteLock
    CopySafeReadWriteLock(const CopySafeReadWriteLock&) : QReadWriteLock() {}
    CopySafeReadWriteLock& operator=(const CopySafeReadWriteLock &) { return *this; }
};

class NvComputer
{
    friend class PcMonitorThread;
    friend class ComputerManager;

private:
    void sortAppList();

    bool updateAppList(QVector<NvApp> newAppList);

    void markDeleted()
    {
        m_Deleted.storeRelease(1);
    }

public:
    bool
    isDeleted() const
    {
        return m_Deleted.loadAcquire() != 0;
    }

    static bool
    isCaTrustedServerId(const QString& id)
    {
        return id.startsWith(QLatin1String(LI_SID_PREFIX_CA));
    }

    // Caller must hold lock (or be the sole owner)
    bool
    isCaTrustedIdentity() const
    {
        return isCaTrustedServerId(serverId);
    }

    NvComputer() = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer(const NvComputer&) = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer& operator=(const NvComputer &) = default;

    explicit NvComputer(NvHTTP& http, QString serverInfo);

    explicit NvComputer(QSettings& settings);

    void
    setRemoteAddress(QHostAddress);

    bool
    update(const NvComputer& that);

    bool
    wake() const;

    enum ReachabilityType
    {
        RI_UNKNOWN,
        RI_LAN,
        RI_VPN,
    };

    static ReachabilityType
    getAddressReachability(const NvAddress& address);

    ReachabilityType
    getActiveAddressReachability() const;

    QVector<NvAddress>
    uniqueAddresses() const;

    void
    serialize(QSettings& settings, bool serializeApps) const;

    // Caller is responsible for synchronizing read access to both hosts
    bool
    isEqualSerialized(const NvComputer& that) const;

    enum PairState
    {
        PS_UNKNOWN,
        PS_PAIRED,
        PS_NOT_PAIRED
    };

    enum ComputerState
    {
        CS_UNKNOWN,
        CS_ONLINE,
        CS_OFFLINE
    };

    enum WakeMethod
    {
        WM_WOL,   // Standard Wake-on-LAN (default)
        WM_HTTP   // HTTP GET request to configured URL
    };

    // Ephemeral traits
    ComputerState state = CS_UNKNOWN;
    PairState pairState = PS_UNKNOWN;
    NvAddress activeAddress;
    uint16_t activeHttpsPort = 0;
    int currentGameId = 0;
    QString gfeVersion;
    QString appVersion;
    QVector<NvDisplayMode> displayModes;
    int maxLumaPixelsHEVC = 0;
    int serverCodecModeSupport = 0;
    QString gpuModel;
    bool isSupportedServerVersion = false;
    QString legacyUniqueId;

    // Persisted traits
    NvAddress localAddress;
    NvAddress remoteAddress;
    NvAddress ipv6Address;
    NvAddress manualAddress;
    QByteArray macAddress;
    QString name;
    bool hasCustomName = false;
    QString uuid;
    QString serverId;
    QSslCertificate serverCert;
    QVector<NvApp> appList;
    bool isNvidiaServerSoftware = false;
    WakeMethod wakeMethod = WM_WOL;
    QString httpWakeUrl;
    // Remember to update isEqualSerialized() when adding fields here!

    // Synchronization
    mutable CopySafeReadWriteLock lock;

private:
    bool performHttpWake(const QString& url, const QString& computerName) const;

    QAtomicInt m_Deleted;
    uint16_t externalPort = 0;
};

Q_DECLARE_METATYPE(QSharedPointer<NvComputer>)
