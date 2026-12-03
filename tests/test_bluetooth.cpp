// Pure parts of the car Bluetooth pairing (bluetooth.h): what the phone asks
// for, how it formats addresses and passkeys, and what it does next.
#include <carfish/bluetooth.h>

#include <QtTest>

using namespace carfish;

class TestBluetooth : public QObject
{
    Q_OBJECT
private slots:
    void addressText()
    {
        QCOMPARE(bluetoothAddressText(QStringLiteral(" aa:bb:cc:0d:1e:ff\n")), QStringLiteral("AA:BB:CC:0D:1E:FF"));
        QCOMPARE(bluetoothAddressText(QString()), QString());
    }

    void devicePath()
    {
        QCOMPARE(bluezDevicePath(QStringLiteral("/org/bluez/hci1"), QStringLiteral("aa:bb:cc:dd:ee:01")),
                 QStringLiteral("/org/bluez/hci1/dev_AA_BB_CC_DD_EE_01"));
    }

    void methodChoice_data()
    {
        QTest::addColumn<QVector<int>>("offered");
        QTest::addColumn<int>("chosen");
        const int numeric = int(BluetoothPairingMethod::NumericComparison);
        const int pin = int(BluetoothPairingMethod::Pin);
        const int passkey = int(BluetoothPairingMethod::PasskeyEntry);
        const int oob = int(BluetoothPairingMethod::OutOfBand);
        QTest::newRow("none listed") << QVector<int>() << numeric;
        QTest::newRow("numeric offered") << QVector<int>{pin, numeric} << numeric;
        QTest::newRow("pin, no numeric") << QVector<int>{passkey, pin} << pin;
        QTest::newRow("first otherwise") << QVector<int>{oob, passkey} << oob;
    }
    void methodChoice()
    {
        QFETCH(QVector<int>, offered);
        QFETCH(int, chosen);
        QCOMPARE(choosePairingMethod(offered), chosen);
    }

    void passkey()
    {
        QCOMPARE(pairingPasskeyText(1234), QStringLiteral("001234"));
        QCOMPARE(pairingPasskeyText(0), QStringLiteral("000000"));
        QCOMPARE(pairingPasskeyText(987654), QStringLiteral("987654"));
        QVERIFY(pairingPasskeyMatches(QStringLiteral("001234"), 1234));
        QVERIFY(pairingPasskeyMatches(QStringLiteral(" 001234 "), 1234));
        QVERIFY(!pairingPasskeyMatches(QStringLiteral("1234"), 1234)); // the car sends six digits
        QVERIFY(!pairingPasskeyMatches(QStringLiteral("001235"), 1234));
    }

    void nextStep()
    {
        QCOMPARE(pairingStep(true, true), PairingStep::Connect);
        QCOMPARE(pairingStep(true, false), PairingStep::RemoveAndPair); // the car lost its key
        QCOMPARE(pairingStep(false, true), PairingStep::Pair);
        QCOMPARE(pairingStep(false, false), PairingStep::Pair);
    }
};

QTEST_GUILESS_MAIN(TestBluetooth)
#include "test_bluetooth.moc"
