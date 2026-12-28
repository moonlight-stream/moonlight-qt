#pragma once

#include "nvcomputer.h"

#include <QObject>

class ComputerManager;
class QTimer;

class ComputerSeeker : public QObject
{
    Q_OBJECT
public:
    explicit ComputerSeeker(ComputerManager *manager, QString computerName, QObject *parent = nullptr);

    void start(int timeout);

signals:
    void computerFound(QSharedPointer<NvComputer> computer);
    void errorTimeout();

private slots:
    void onComputerUpdated(QSharedPointer<NvComputer> computer);
    void onTimeout();

private:
    bool matchComputer(QSharedPointer<NvComputer> computer) const;
    QSharedPointer<NvComputer> findMatchingComputer() const;
    bool isOnline(QSharedPointer<NvComputer> computer) const;

private:
    ComputerManager *m_ComputerManager;
    QString m_ComputerName;
    NvAddress m_SearchAddress;
    QTimer *m_TimeoutTimer;
};
