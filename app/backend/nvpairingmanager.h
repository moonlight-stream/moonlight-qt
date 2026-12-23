#pragma once

#include "identitymanager.h"
#include "nvhttp.h"

class NvPairingManager
{
public:
    enum PairState
    {
        PAIRED,
        PIN_WRONG,
        FAILED,
        ALREADY_IN_PROGRESS
    };

    explicit NvPairingManager(NvComputer* computer);

    ~NvPairingManager();

    PairState
    pair(QString appVersion, QString pin, QSslCertificate& serverCert);

private:
    struct ComputerSnapshot
    {
        NvAddress activeAddress;
        uint16_t activeHttpsPort;
        QSslCertificate serverCert;
        bool useTrueUid;
        bool isCaTrusted;
        QString serverId;

        explicit ComputerSnapshot(NvComputer* computer);
    };

    explicit NvPairingManager(const ComputerSnapshot& snapshot);

    NvHTTP m_Http;
    QString m_ExpectedServerId;
};
