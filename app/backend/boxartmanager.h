#pragma once

#include "computermanager.h"
#include <QDir>
#include <QPair>
#include <QSet>
#include <QThreadPool>
#include <QUrl>

class BoxArtManager : public QObject
{
    Q_OBJECT

    friend class NetworkBoxArtLoadTask;

public:
    explicit BoxArtManager(QObject *parent = nullptr);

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
    getFilePathForBoxArt(QSharedPointer<NvComputer> computer, int appId);

    QDir m_BoxArtDir;
    QThreadPool m_ThreadPool;
    QSet<QPair<QString, int>> m_PendingFetches;
};
