#include "computermodel.h"

#include <QRunnable>
#include <QThreadPool>

ComputerModel::ComputerModel(QObject* object)
    : QAbstractListModel(object) {}

void ComputerModel::initialize(ComputerManager* computerManager)
{
    m_ComputerManager = computerManager;
    connect(m_ComputerManager, &ComputerManager::computerStateChanged,
            this, &ComputerModel::handleComputerStateChanged);
    connect(m_ComputerManager, &ComputerManager::pairingCompleted,
            this, &ComputerModel::handlePairingCompleted);

    m_Computers = m_ComputerManager->getComputers();
}

QVariant ComputerModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid()) {
        return QVariant();
    }

    Q_ASSERT(index.row() >= 0 && index.row() < m_Computers.count());

    QSharedPointer<NvComputer> computer = m_Computers[index.row()];
    QReadLocker lock(&computer->lock);

    switch (role) {
    case NameRole:
        return computer->name;
    case OnlineRole:
        return computer->state == NvComputer::CS_ONLINE;
    case PairedRole:
        return computer->pairState == NvComputer::PS_PAIRED;
    case BusyRole:
        return computer->currentGameId != 0;
    case WakeableRole:
        // Wakeable depends on the configured wake method
        if (computer->wakeMethod == NvComputer::WM_HTTP) {
            return !computer->httpWakeUrl.isEmpty();
        } else {
            return !computer->macAddress.isEmpty();
        }
    case StatusUnknownRole:
        return computer->state == NvComputer::CS_UNKNOWN;
    case ServerSupportedRole:
        return computer->isSupportedServerVersion;
    case DetailsRole: {
        QString state, pairState;

        switch (computer->state) {
        case NvComputer::CS_ONLINE:
            state = tr("Online");
            break;
        case NvComputer::CS_OFFLINE:
            state = tr("Offline");
            break;
        default:
            state = tr("Unknown");
            break;
        }

        switch (computer->pairState) {
        case NvComputer::PS_PAIRED:
            pairState = tr("Paired");
            break;
        case NvComputer::PS_NOT_PAIRED:
            pairState = tr("Unpaired");
            break;
        default:
            pairState = tr("Unknown");
            break;
        }

        return tr("Name: %1").arg(computer->name) + '\n' +
               tr("Status: %1").arg(state) + '\n' +
               tr("Active Address: %1").arg(computer->activeAddress.toString()) + '\n' +
               tr("UUID: %1").arg(computer->serverId.isEmpty() ? computer->uuid : computer->serverId) + '\n' +
               tr("Local Address: %1").arg(computer->localAddress.toString()) + '\n' +
               tr("Remote Address: %1").arg(computer->remoteAddress.toString()) + '\n' +
               tr("IPv6 Address: %1").arg(computer->ipv6Address.toString()) + '\n' +
               tr("Manual Address: %1").arg(computer->manualAddress.toString()) + '\n' +
               tr("MAC Address: %1").arg(computer->macAddress.isEmpty() ? tr("Unknown") : QString(computer->macAddress.toHex(':'))) + '\n' +
               tr("Pair State: %1").arg(pairState) + '\n' +
               tr("Running Game ID: %1").arg(computer->state == NvComputer::CS_ONLINE ? QString::number(computer->currentGameId) : tr("Unknown")) + '\n' +
               tr("HTTPS Port: %1").arg(computer->state == NvComputer::CS_ONLINE ? QString::number(computer->activeHttpsPort) : tr("Unknown"));
    }
    case UuidRole:
        return computer->uuid;
    default:
        return QVariant();
    }
}

int ComputerModel::rowCount(const QModelIndex& parent) const
{
    // We should not return a count for valid index values,
    // only the parent (which will not have a "valid" index).
    if (parent.isValid()) {
        return 0;
    }

    return m_Computers.count();
}

QHash<int, QByteArray> ComputerModel::roleNames() const
{
    QHash<int, QByteArray> names;

    names[NameRole] = "name";
    names[OnlineRole] = "online";
    names[PairedRole] = "paired";
    names[BusyRole] = "busy";
    names[WakeableRole] = "wakeable";
    names[StatusUnknownRole] = "statusUnknown";
    names[ServerSupportedRole] = "serverSupported";
    names[DetailsRole] = "details";
    names[UuidRole] = "uuid";

    return names;
}

Session* ComputerModel::createSessionForCurrentGame(int computerIndex)
{
    Q_ASSERT(computerIndex >= 0 && computerIndex < m_Computers.count());

    QSharedPointer<NvComputer> computer = m_Computers[computerIndex];

    // We must currently be streaming a game to use this function
    Q_ASSERT(computer->currentGameId != 0);

    for (NvApp& app : computer->appList) {
        if (app.id == computer->currentGameId) {
            return new Session(computer, app);
        }
    }

    // We have a current running app but it's not in our app list
    Q_ASSERT(false);
    return nullptr;
}

void ComputerModel::deleteComputer(QString uuid)
{
    for (int i = 0; i < m_Computers.count(); i++) {
        if (m_Computers[i]->uuid == uuid) {
            beginRemoveRows(QModelIndex(), i, i);

            if (uuid == m_PairingComputerUuid) {
                m_PairingComputerUuid.clear();
            }

            m_ComputerManager->deleteHost(m_Computers[i]);

            // Remove the item from our model
            m_Computers.removeAt(i);

            endRemoveRows();
            break;
        }
    }
}

class DeferredWakeHostTask : public QRunnable
{
public:
    DeferredWakeHostTask(QSharedPointer<NvComputer> computer)
        : m_Computer(computer) {}

    void run()
    {
        m_Computer->wake();
    }

private:
    QSharedPointer<NvComputer> m_Computer;
};

void ComputerModel::wakeComputer(int computerIndex)
{
    Q_ASSERT(computerIndex >= 0 && computerIndex < m_Computers.count());

    DeferredWakeHostTask* wakeTask = new DeferredWakeHostTask(m_Computers[computerIndex]);
    QThreadPool::globalInstance()->start(wakeTask);
}

void ComputerModel::renameComputer(QString uuid, QString name)
{
    for (int i = 0; i < m_Computers.count(); i++) {
        if (m_Computers[i]->uuid == uuid) {
            m_ComputerManager->renameHost(m_Computers[i], name);
            break;
        }
    }
}

void ComputerModel::configureWake(QString uuid, int wakeMethod, QString httpWakeUrl)
{
    for (int i = 0; i < m_Computers.count(); i++) {
        if (m_Computers[i]->uuid == uuid) {
            QSharedPointer<NvComputer> computer = m_Computers[i];

            {
                QWriteLocker lock(&computer->lock);
                computer->wakeMethod = static_cast<NvComputer::WakeMethod>(wakeMethod);
                computer->httpWakeUrl = httpWakeUrl;
            }

            m_ComputerManager->clientSideAttributeUpdated(computer);
            break;
        }
    }
}

int ComputerModel::getWakeMethod(int computerIndex)
{
    Q_ASSERT(computerIndex >= 0 && computerIndex < m_Computers.count());
    QSharedPointer<NvComputer> computer = m_Computers[computerIndex];
    QReadLocker lock(&computer->lock);
    return static_cast<int>(computer->wakeMethod);
}

QString ComputerModel::getHttpWakeUrl(int computerIndex)
{
    Q_ASSERT(computerIndex >= 0 && computerIndex < m_Computers.count());
    QSharedPointer<NvComputer> computer = m_Computers[computerIndex];
    QReadLocker lock(&computer->lock);
    return computer->httpWakeUrl;
}

bool ComputerModel::isValidWakeUrl(QString url)
{
    if (url.isEmpty()) {
        return false;
    }
    QUrl qurl(url);
    return qurl.isValid() &&
           (qurl.scheme() == "http" || qurl.scheme() == "https") &&
           !qurl.host().isEmpty();
}

QString ComputerModel::generatePinString()
{
    return m_ComputerManager->generatePinString();
}

class DeferredTestConnectionTask : public QObject, public QRunnable
{
    Q_OBJECT
public:
    void run()
    {
        unsigned int portTestResult = LiTestClientConnectivity("qt.conntest.moonlight-stream.org", 443, ML_PORT_FLAG_ALL);
        if (portTestResult == ML_TEST_RESULT_INCONCLUSIVE) {
            emit connectionTestCompleted(-1, QString());
        }
        else {
            char blockedPorts[512];
            LiStringifyPortFlags(portTestResult, "\n", blockedPorts, sizeof(blockedPorts));
            emit connectionTestCompleted(portTestResult, QString(blockedPorts));
        }
    }

signals:
    void connectionTestCompleted(int result, QString blockedPorts);
};

void ComputerModel::testConnectionForComputer(int)
{
    DeferredTestConnectionTask* testConnectionTask = new DeferredTestConnectionTask();
    QObject::connect(testConnectionTask, &DeferredTestConnectionTask::connectionTestCompleted,
                     this, &ComputerModel::connectionTestCompleted);
    QThreadPool::globalInstance()->start(testConnectionTask);
}

void ComputerModel::pairComputer(int computerIndex, QString pin)
{
    Q_ASSERT(computerIndex >= 0 && computerIndex < m_Computers.count());

    m_PairingComputerUuid = m_Computers[computerIndex]->uuid;
    m_ComputerManager->pairHost(m_Computers[computerIndex], pin);
}

void ComputerModel::handlePairingCompleted(QSharedPointer<NvComputer> computer, QString error)
{
    if (computer->uuid != m_PairingComputerUuid) {
        return;
    }

    m_PairingComputerUuid.clear();
    emit pairingCompleted(error.isEmpty() ? QVariant() : error);
}

void ComputerModel::handleComputerStateChanged(QSharedPointer<NvComputer> computer)
{
    QVector<QSharedPointer<NvComputer>> newComputerList = m_ComputerManager->getComputers();

    // Reset the model if the structural layout of the list has changed
    if (m_Computers != newComputerList) {
        beginResetModel();
        m_Computers = newComputerList;
        endResetModel();
    }
    else {
        // Let the view know that this specific computer changed
        int index = m_Computers.indexOf(computer);
        if (index >= 0) {
            emit dataChanged(createIndex(index, 0), createIndex(index, 0));
        }
    }
}

#include "computermodel.moc"
