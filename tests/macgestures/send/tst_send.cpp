#include <QtTest>

#include <cmath>
#include <cstring>

#include "events.h"
#include "fakehost.h"
#include "macgesture_send.h"

static mac_gesture::record decode(const QByteArray& packet)
{
    mac_gesture::record out {};
    if (packet.size() == sizeof(out)) {
        memcpy(&out, packet.constData(), sizeof(out));
    }
    return out;
}

static qint64 phaseOf(const QByteArray& packet)
{
    return decode(packet).integers[6];
}

class TestMacGestureSend : public QObject
{
    Q_OBJECT

private slots:
    void init()
    {
        FakeHost::reset();
    }

    void forwardsWholeGesture()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Changed, 0.125).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Changed, -0.03125).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Ended, 0.0625).get(), true));

        QCOMPARE(FakeHost::sent.size(), 4);
        const int phases[] = {Began, Changed, Changed, Ended};
        const double deltas[] = {0, 0.125, -0.03125, 0.0625};
        for (int i = 0; i < 4; i++) {
            const auto fields = decode(FakeHost::sent[i]);
            QCOMPARE(fields.kind, 29u);
            QCOMPARE(fields.integers[0], qint64(Pinch));
            QCOMPARE(fields.integers[6], qint64(phases[i]));
            QCOMPARE(fields.reals[1], deltas[i]);
        }
    }

    void forwardsEveryFamily_data()
    {
        QTest::addColumn<int>("type");
        QTest::addColumn<int>("kind");
        QTest::newRow("rotation") << 29 << 5;
        QTest::newRow("pinch") << 29 << 8;
        QTest::newRow("navigation swipe") << 29 << 16;
        QTest::newRow("dock swipe companion") << 29 << 23;
        QTest::newRow("fluid companion") << 29 << 27;
        QTest::newRow("dock swipe") << 30 << 23;
        QTest::newRow("dock pinch") << 30 << 8;
        QTest::newRow("dock smart zoom") << 30 << 22;
        QTest::newRow("fluid") << 31 << 27;
    }

    void forwardsEveryFamily()
    {
        QFETCH(int, type);
        QFETCH(int, kind);

        MacGestureSend sender;
        for (int phase : {Began, Changed, Ended}) {
            QVERIFY(sender.forward(gesture(kind, phase, 0, type).get(), true));
        }
        QCOMPARE(FakeHost::sent.size(), 3);
    }

    // A smart zoom is a single event without phases
    void forwardsRepeatedSmartZoom()
    {
        MacGestureSend sender;
        for (int i = 0; i < 3; i++) {
            QVERIFY(sender.forward(gesture(SmartZoom, None).get(), true));
            sender.cancel();
        }
        QCOMPARE(FakeHost::sent.size(), 6);
        QCOMPARE(FakeHost::cancels(), 3);
    }

    void forwardsScrollWithMomentum()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(scroll(MayBegin).get(), true));
        QVERIFY(sender.forward(scroll(Began).get(), true));
        QVERIFY(sender.forward(scroll(Changed).get(), true));
        QVERIFY(sender.forward(scroll(Ended).get(), true));
        for (int momentum : {1, 2, 3}) {
            QVERIFY(sender.forward(scroll(None, momentum).get(), true));
        }

        QCOMPARE(FakeHost::sent.size(), 7);
        const auto fields = decode(FakeHost::sent[2]);
        QCOMPARE(fields.kind, unsigned(kCGEventScrollWheel));
        QCOMPARE(fields.scroll[4], 13.0);
        QCOMPARE(fields.scroll[5], -14.0);
        QCOMPARE(fields.scroll[6], double(Changed));
        QCOMPARE(decode(FakeHost::sent[6]).scroll[7], 3.0);
    }

    // The host reads this layout straight off the wire
    void keepsWireLayout()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Rotation, Began, 4.5).get(), true));

        const QByteArray packet = FakeHost::sent[0];
        QCOMPARE(packet.size(), 296);
        QCOMPARE(packet.left(16), QByteArray::fromHex("1d000000000000000500000000000000"));
        QCOMPARE(packet.mid(8 + 6 * 8, 8), QByteArray::fromHex("0100000000000000"));
        QCOMPARE(packet.mid(8 + 12 * 8 + 1 * 8, 8), QByteArray::fromHex("0000000000001240"));
        QCOMPARE(packet.right(9 * 8), QByteArray(9 * 8, 0));
    }

    void ignoresOrdinaryInput_data()
    {
        QTest::addColumn<int>("type");
        QTest::addColumn<int>("kind");
        QTest::newRow("left down") << int(kCGEventLeftMouseDown) << 0;
        QTest::newRow("left up") << int(kCGEventLeftMouseUp) << 0;
        QTest::newRow("move") << int(kCGEventMouseMoved) << 0;
        QTest::newRow("key down") << int(kCGEventKeyDown) << 0;
        QTest::newRow("key up") << int(kCGEventKeyUp) << 0;
        QTest::newRow("modifiers") << int(kCGEventFlagsChanged) << 0;
        QTest::newRow("wheel without phases") << int(kCGEventScrollWheel) << 0;
        QTest::newRow("raw contact") << 29 << 0;
        QTest::newRow("force touch") << 29 << 32;
    }

    void ignoresOrdinaryInput()
    {
        QFETCH(int, type);
        QFETCH(int, kind);

        // Neither sent, nor the end of a gesture that is under way
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(!sender.forward(gesture(kind, Began, 0, type).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);
    }

    void ignoresReplayedEvents()
    {
        MacGestureSend sender;
        const auto event = gesture(Pinch, Began);
        CGEventSetIntegerValueField(event.get(), kCGEventSourceUserData, mac_gesture::replay_tag);
        QVERIFY(!sender.forward(event.get(), true));
        QVERIFY(FakeHost::sent.isEmpty());
    }

    void sendsNothingToUnsupportedHost()
    {
        FakeHost::supported = false;
        MacGestureSend sender;
        QVERIFY(!sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(FakeHost::sent.isEmpty());
    }

    void sendsNothingWhileInactive()
    {
        MacGestureSend sender;
        QVERIFY(!sender.forward(gesture(Pinch, Began).get(), false));
        QVERIFY(FakeHost::sent.isEmpty());
    }

    void cancelsOnceWhenInactive()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), false));
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), false));
        sender.cancel();
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    void invalidValuesStayLocal()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(!sender.forward(gesture(Pinch, Changed, 1e300).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    void failedSendStaysLocalAndCancels()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    // The host saw this gesture end. Later updates would start a new one there
    // without a beginning, and take its real end away from the local Mac.
    void restOfFailedGestureStaysLocal_data()
    {
        QTest::addColumn<int>("nextPhase");
        QTest::newRow("until the next one begins") << int(Began);
        QTest::newRow("until the next one may begin") << int(MayBegin);
    }

    void restOfFailedGestureStaysLocal()
    {
        QFETCH(int, nextPhase);

        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));

        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);

        QVERIFY(sender.forward(gesture(Pinch, nextPhase).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 4);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    void gestureThatCouldNotStartStaysLocal()
    {
        MacGestureSend sender;
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));
        QVERIFY(!sender.forward(gesture(Pinch, Ended).get(), true));
        QVERIFY(FakeHost::sent.isEmpty());
    }

    // A cancel applies to everything in flight, not just the gesture that failed
    void cancelEndsParallelGestures()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Rotation, Began).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));
        QVERIFY(!sender.forward(gesture(Rotation, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 3);

        // but it doesn't affect one which hasn't begun yet
        QVERIFY(sender.forward(gesture(SmartZoom, None).get(), true));
    }

    void restOfFailedScrollStaysLocal_data()
    {
        QTest::addColumn<int>("nextPhase");
        QTest::newRow("until the next one begins") << int(Began);
        QTest::newRow("until the next one may begin") << int(MayBegin);
    }

    void restOfFailedScrollStaysLocal()
    {
        QFETCH(int, nextPhase);

        MacGestureSend sender;
        QVERIFY(sender.forward(scroll(Began).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(scroll(Changed).get(), true));
        QVERIFY(!sender.forward(scroll(Changed).get(), true));
        QVERIFY(!sender.forward(scroll(Ended).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);

        QVERIFY(sender.forward(scroll(nextPhase).get(), true));
    }

    void momentumOfFailedScrollStaysLocal()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(scroll(Began).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(scroll(Changed).get(), true));
        QVERIFY(!sender.forward(scroll(Ended).get(), true));
        for (int momentum : {1, 2, 3}) {
            QVERIFY(!sender.forward(scroll(None, momentum).get(), true));
        }
        QCOMPARE(FakeHost::sent.size(), 2);
    }

    void gestureLeavingStreamStaysLocal()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), false));
        QVERIFY(!sender.forward(gesture(Pinch, Changed).get(), true));
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    // Only gestures which were cut off are held back. The phases of these events
    // are undocumented, so one without a beginning isn't dropped on principle.
    void cancelAfterFinishedGestureHoldsNothingBack_data()
    {
        QTest::addColumn<int>("phase");
        QTest::newRow("ended") << int(Ended);
        QTest::newRow("cancelled") << int(Cancelled);
    }

    void cancelAfterFinishedGestureHoldsNothingBack()
    {
        QFETCH(int, phase);

        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        QVERIFY(sender.forward(gesture(Pinch, phase).get(), true));
        QVERIFY(sender.forward(scroll(Began).get(), true));
        QVERIFY(sender.forward(scroll(Cancelled).get(), true));
        sender.cancel();
        QVERIFY(sender.forward(gesture(Pinch, Changed).get(), true));
        QVERIFY(sender.forward(scroll(Changed).get(), true));
    }

    void gestureWithoutBeginningIsHeldBackUntilItsEnd()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(DockSwipe, Changed).get(), true));
        FakeHost::failSends = 1;
        QVERIFY(!sender.forward(gesture(DockSwipe, Changed).get(), true));
        QVERIFY(!sender.forward(gesture(DockSwipe, Changed).get(), true));
        QVERIFY(!sender.forward(gesture(DockSwipe, Ended).get(), true));
        QVERIFY(sender.forward(gesture(DockSwipe, Changed).get(), true));
    }

    void laterCancelDoesNotHoldBackAgain()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(DockSwipe, Changed).get(), true));
        sender.cancel();
        QVERIFY(!sender.forward(gesture(DockSwipe, Ended).get(), true));
        sender.cancel();
        QVERIFY(sender.forward(gesture(DockSwipe, Changed).get(), true));
    }

    void momentumHeldBackUntilItsEnd()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(scroll(None, 1).get(), true));
        sender.cancel();
        QVERIFY(!sender.forward(scroll(None, 2).get(), true));
        QVERIFY(!sender.forward(scroll(None, 3).get(), true));
        QVERIFY(sender.forward(scroll(None, 1).get(), true));
    }

    // The host must see the old gesture end before a new one begins
    void retriesFailedCancelBeforeNextGesture()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        FakeHost::failCancels = 1;
        sender.cancel();
        QCOMPARE(FakeHost::sent.size(), 1);

        QVERIFY(sender.forward(gesture(Rotation, Began).get(), true));
        QCOMPARE(FakeHost::sent.size(), 3);
        QVERIFY(FakeHost::sent[1].isEmpty());
        QCOMPARE(phaseOf(FakeHost::sent[2]), qint64(Began));
    }

    void sendsNothingWhileCancelIsOwed()
    {
        MacGestureSend sender;
        QVERIFY(sender.forward(gesture(Pinch, Began).get(), true));
        FakeHost::failCancels = 3;
        sender.cancel();

        QVERIFY(!sender.forward(gesture(Rotation, Began).get(), true));
        QCOMPARE(FakeHost::sent.size(), 1);

        // Began was handled locally, so the rest is too
        FakeHost::failCancels = 0;
        QVERIFY(!sender.forward(gesture(Rotation, Changed).get(), true));
        QVERIFY(sender.forward(gesture(Rotation, Began).get(), true));
        QCOMPARE(FakeHost::sent.size(), 3);
        QVERIFY(FakeHost::sent[1].isEmpty());
    }
};

QTEST_APPLESS_MAIN(TestMacGestureSend)
#include "tst_send.moc"
