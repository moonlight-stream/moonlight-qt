#include "computerseeker.h"
#include "computermanager.h"
#include <QHostAddress>
#include <QTimer>
#include <QRunnable>
#include <QThreadPool>
#include <QUrl>

ComputerSeeker::ComputerSeeker(ComputerManager *manager, QString computerName, QObject *parent)
    : QObject(parent), m_ComputerManager(manager), m_ComputerName(computerName),
      m_TimeoutTimer(new QTimer(this))
{
    // Handle an unbracketed IPv6 address
    if (QHostAddress(m_ComputerName).protocol() == QAbstractSocket::IPv6Protocol) {
        m_SearchAddress = NvAddress(m_ComputerName, 0);
    }
    else {
        // Handle a bracketed IPv6 address, hostname, IPv4 address, etc
        QUrl url("moonlight://" + m_ComputerName, QUrl::StrictMode);
        if (url.isValid() &&
            !url.host().isEmpty() &&
            url.port(-1) != 0 &&
            url.path().isEmpty() &&
            !url.hasQuery() &&
            !url.hasFragment() &&
            url.userInfo().isEmpty()) {
            m_SearchAddress = NvAddress(url.host(), url.port(0));
        }
    }

    // If we know this computer, send a WOL packet to wake it up in case it is asleep.
    // Run on thread pool since HTTP wake may block for up to 10 seconds.
    QSharedPointer<NvComputer> matchingComputer = findMatchingComputer();
    if (matchingComputer) {
        QThreadPool::globalInstance()->start(QRunnable::create([matchingComputer]() {
            matchingComputer->wake();
        }));
    }

    m_TimeoutTimer->setSingleShot(true);
    connect(m_TimeoutTimer, &QTimer::timeout,
            this, &ComputerSeeker::onTimeout);
    connect(m_ComputerManager, &ComputerManager::computerStateChanged,
            this, &ComputerSeeker::onComputerUpdated);
}

void ComputerSeeker::start(int timeout)
{
    m_TimeoutTimer->start(timeout);

    // If we don't know this computer by name, address, or UUID, try adding it
    // manually and see if we can find it by address, hostname, or mDNS.
    //
    // NB: We don't do this unconditionally because it will wipe out the user's
    // manual address if they pass another reachable hostname/address.
    if (!findMatchingComputer()) {
        m_ComputerManager->addNewHostManually(m_ComputerName);
    }

    m_ComputerManager->startPolling();
}

void ComputerSeeker::onComputerUpdated(QSharedPointer<NvComputer> computer)
{
    if (!m_TimeoutTimer->isActive()) {
        return;
    }
    if (matchComputer(computer) && isOnline(computer)) {
        m_ComputerManager->stopPollingAsync();
        m_TimeoutTimer->stop();
        emit computerFound(computer);
    }
}

bool ComputerSeeker::matchComputer(QSharedPointer<NvComputer> computer) const
{
    QString value = m_ComputerName.toLower();

    {
        QReadLocker lock(&computer->lock);
        if (computer->name.toLower() == value ||
            computer->uuid.toLower() == value ||
            (!computer->serverId.isEmpty() && computer->serverId.toLower() == value)) {
            return true;
        }
    }

    const auto uniqueAddresses = computer->uniqueAddresses();
    for (const NvAddress& addr : uniqueAddresses) {
        if (addr.address().toLower() == value || addr.toString().toLower() == value) {
            return true;
        }

        if (!m_SearchAddress.isNull() &&
            addr.address().compare(m_SearchAddress.address(), Qt::CaseInsensitive) == 0 &&
            (m_SearchAddress.port() == 0 || m_SearchAddress.port() == addr.port())) {
            return true;
        }
    }

    return false;
}

QSharedPointer<NvComputer> ComputerSeeker::findMatchingComputer() const
{
    const auto computers = m_ComputerManager->getComputers();
    for (const QSharedPointer<NvComputer>& computer : computers) {
        if (this->matchComputer(computer)) {
            return computer;
        }
    }

    return QSharedPointer<NvComputer>();
}

bool ComputerSeeker::isOnline(QSharedPointer<NvComputer> computer) const
{
    QReadLocker lock(&computer->lock);
    return computer->state == NvComputer::CS_ONLINE;
}

void ComputerSeeker::onTimeout()
{
    m_TimeoutTimer->stop();
    m_ComputerManager->stopPollingAsync();
    emit errorTimeout();
}
