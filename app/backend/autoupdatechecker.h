#pragma once

#include <QObject>
#include <QNetworkAccessManager>
#include <QVersionNumber>

class AutoUpdateChecker : public QObject
{
    Q_OBJECT
public:
    explicit AutoUpdateChecker(QObject *parent = nullptr);

    Q_INVOKABLE void start();

signals:
    void onUpdateAvailable(QString newVersion, QString url);

private slots:
    void handleUpdateCheckRequestFinished(QNetworkReply* reply);

private:
    QString getPlatform();

    QVersionNumber m_CurrentVersion;
    QNetworkAccessManager* m_Nam;
};
