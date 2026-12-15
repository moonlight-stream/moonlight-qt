#pragma once

#include "backend/nvcomputer.h"

#include <QObject>
#include <QVariant>

class ComputerManager;
class Session;
class StreamingPreferences;

namespace CliPair
{

class Event;
class LauncherPrivate;

class Launcher : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE_D(m_DPtr, Launcher)

public:
    explicit Launcher(QString computer, QString predefinedPin,
                      QObject *parent = nullptr);
    ~Launcher();
    Q_INVOKABLE void execute(ComputerManager *manager);
    Q_INVOKABLE bool isExecuted() const;

signals:
    void searchingComputer();
    void pairing(QString pcName, QString pin);
    void failed(QString text);
    void success();

private slots:
    void onComputerFound(QSharedPointer<NvComputer> computer);
    void onPairingCompleted(QSharedPointer<NvComputer> computer, QString error);
    void onTimeout();

private:
    QScopedPointer<LauncherPrivate> m_DPtr;
};

}
