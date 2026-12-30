#pragma once

#include "computermanager.h"
#include <atomic>
#include <QPair>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <QUrl>

class BoxArtManager : public QObject
{
    Q_OBJECT

    friend class NetworkBoxArtLoadTask;

public:
    explicit BoxArtManager(QObject *parent = nullptr);
    ~BoxArtManager();

    QUrl
    loadBoxArt(QSharedPointer<NvComputer> computer, NvApp& app);

    static
    void
    deleteBoxArt(QSharedPointer<NvComputer> computer);

signals:
    void
    boxArtLoadComplete(QSharedPointer<NvComputer> computer, NvApp app, QUrl image);

public slots:

private slots:
    void
    handleBoxArtLoadComplete(QSharedPointer<NvComputer> computer, NvApp app, QUrl image);

private:
    QUrl
    loadBoxArtFromNetwork(QSharedPointer<NvComputer> computer, int appId);

    QString
    getFilePathForBoxArt(QSharedPointer<NvComputer> computer, int appId) const;

    QString m_BoxArtDir;
    std::atomic<bool> m_Abort{false};
    QThreadPool m_ThreadPool;
    QSet<QPair<QString, int>> m_PendingFetches;
};
