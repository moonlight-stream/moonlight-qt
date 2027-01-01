#include <QtTest>

#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>

#include "settings/streamingpreferences.h"
#include "isolatedsettings.h"
#include "utils.h"

bool WMUtils::isRunningWayland() { return false; }
bool WMUtils::isGpuSlow() { return false; }

class FakeSystemProperties : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool isDarwin MEMBER isDarwin CONSTANT)

public:
    bool isDarwin = true;
};

class TestMacGestureSettings : public QObject
{
    Q_OBJECT

private:
    IsolatedSettings m_Settings;
    StreamingPreferences* m_Prefs = nullptr;
    QQmlEngine m_Engine;

    // The actual checkbox from the settings page, without the rest of the page
    QByteArray checkBoxSource()
    {
        QFile file(SETTINGS_VIEW);
        if (!file.open(QFile::ReadOnly)) {
            return QByteArray();
        }
        const QByteArray page = file.readAll();
        const qsizetype start = page.lastIndexOf("CheckBox {", page.indexOf("id: macGesturesCheck"));
        int depth = 0;
        for (qsizetype i = page.indexOf('{', start); start >= 0 && i < page.size(); i++) {
            depth += page[i] == '{' ? 1 : page[i] == '}' ? -1 : 0;
            if (depth == 0) {
                return page.mid(start, i + 1 - start);
            }
        }
        return QByteArray();
    }

    QObject* createCheckBox()
    {
        QQmlComponent component(&m_Engine);
        component.setData("import QtQuick\n"
                          "import QtQuick.Controls\n"
                          "import StreamingPreferences 1.0\n"
                          "import SystemProperties 1.0\n"
                          "Item { width: 400; height: 100; property alias checkBox: macGesturesCheck\n"
                          + checkBoxSource() + "}", QUrl());
        QObject* item = component.create();
        if (!item) {
            qWarning() << component.errors();
            return nullptr;
        }
        item->setParent(this);
        return item->property("checkBox").value<QObject*>();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_Settings.isValid());
        m_Prefs = StreamingPreferences::get(&m_Engine);
        qmlRegisterSingletonInstance("StreamingPreferences", 1, 0, "StreamingPreferences", m_Prefs);
        qmlRegisterSingletonInstance("SystemProperties", 1, 0, "SystemProperties", new FakeSystemProperties);
    }

    void init()
    {
        QSettings().clear();
        m_Prefs->reload();
    }

    void isOffByDefault()
    {
        QCOMPARE(m_Prefs->macGestures, false);
    }

    void choiceIsSaved()
    {
        m_Prefs->macGestures = true;
        m_Prefs->save();
        m_Prefs->macGestures = false;
        m_Prefs->reload();
        QCOMPARE(m_Prefs->macGestures, true);
    }

    void reportsWhetherBuildSupportsGestures()
    {
        QCOMPARE(m_Prefs->property("macGesturesSupported"), QVariant(bool(EXPECT_MAC_GESTURES)));
    }

    void offersSettingOnlyIfSupported_data()
    {
        QTest::addColumn<bool>("enabled");
        QTest::newRow("off") << false;
        QTest::newRow("still on from another build") << true;
    }

    void offersSettingOnlyIfSupported()
    {
        QFETCH(bool, enabled);

        m_Prefs->macGestures = enabled;
        QObject* checkBox = createCheckBox();
        QVERIFY(checkBox);
        QCOMPARE(checkBox->property("visible").toBool(), bool(EXPECT_MAC_GESTURES));
        QCOMPARE(checkBox->property("checked").toBool(), enabled);
        QCOMPARE(m_Prefs->macGestures, enabled);
    }

    void checkBoxChangesSetting()
    {
        QObject* checkBox = createCheckBox();
        QVERIFY(checkBox);
        for (bool enabled : {true, false}) {
            checkBox->setProperty("checked", enabled);
            QVERIFY(QMetaObject::invokeMethod(checkBox, "toggled"));
            QCOMPARE(m_Prefs->macGestures, enabled);
        }
    }
};

int main(int argc, char* argv[])
{
    // Never open a window or leave anything in the user's caches
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QML_DISABLE_DISK_CACHE", "1");
    QQuickStyle::setStyle("Basic");
    QGuiApplication app(argc, argv);
    TestMacGestureSettings test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_settings.moc"
