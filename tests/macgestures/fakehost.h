#pragma once

#include <Limelight.h>
#include <QByteArray>
#include <QList>

// Stands in for moonlight-common-c. Records what would reach the host.
namespace FakeHost {
    inline bool supported = true;
    inline QList<QByteArray> sent; // An empty entry is a cancel
    inline int failSends = 0;      // Reject this many gesture packets
    inline int failCancels = 0;    // Reject this many cancels

    inline void reset()
    {
        supported = true;
        sent.clear();
        failSends = failCancels = 0;
    }

    inline int cancels()
    {
        return sent.count(QByteArray());
    }
}

extern "C" bool LiSupportsMacGestureEvents(void)
{
    return FakeHost::supported;
}

extern "C" int LiSendMacGestureEvent(const uint8_t* data, size_t length)
{
    int& failures = length ? FakeHost::failSends : FakeHost::failCancels;
    if (failures > 0) {
        failures--;
        return -1;
    }
    FakeHost::sent.append(QByteArray(reinterpret_cast<const char*>(data), length));
    return 0;
}
