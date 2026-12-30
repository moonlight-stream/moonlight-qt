#pragma once

#include <QString>
#include <QtGlobal>

#include "settings/streamingpreferences.h"

class DiscordIpcWorker;
class QThread;

class RichPresenceManager
{
public:
    RichPresenceManager(StreamingPreferences& prefs, QString gameName);
    ~RichPresenceManager();

private:
    Q_DISABLE_COPY(RichPresenceManager)

    QThread* m_Thread;
    DiscordIpcWorker* m_Worker;
};
