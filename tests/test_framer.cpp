// Framing rules that real head units depend on (see docs/aap-framing.md).
#include <carfish/framer.h>

#include <QtEndian>
#include <QtTest>

using namespace carfish;

namespace {

QByteArray pattern(int size)
{
    QByteArray b(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        b[i] = char(i * 7 + 3);
    return b;
}

Message message(quint8 channel, int bodySize, bool encrypted = false)
{
    Message m;
    m.channel = channel;
    m.encrypted = encrypted;
    m.payload = makePayload(0x8000, pattern(bodySize));
    return m;
}

// Stand-in for TLS: AES-GCM adds 5 header + 8 nonce + 16 tag bytes per record.
bool fakeEncrypt(const QByteArray &in, QByteArray &out)
{
    out = QByteArray(5 + 8, 'H') + in + QByteArray(16, 'T');
    return true;
}
bool fakeDecrypt(const QByteArray &in, QByteArray &out)
{
    if (in.size() < kTlsOverhead)
        return false;
    out = in.mid(13, in.size() - kTlsOverhead);
    return true;
}

QVector<Message> decodeAll(const QVector<QByteArray> &frames, bool byteByByte = false)
{
    Framer rx;
    rx.setDecrypt(fakeDecrypt);
    QVector<Message> out;
    auto sink = [&](const Message &m) { out.append(m); };
    for (const QByteArray &f : frames) {
        if (byteByByte) {
            for (int i = 0; i < f.size(); ++i)
                if (!rx.feed(f.mid(i, 1), sink))
                    return {};
        } else if (!rx.feed(f, sink)) {
            return {};
        }
    }
    return out;
}

} // namespace

class TestFramer : public QObject
{
    Q_OBJECT
private slots:
    void singleFrame()
    {
        Framer tx;
        const Message m = message(3, 100);
        const QVector<QByteArray> frames = tx.encodeFrames(m);
        QCOMPARE(frames.size(), 1);
        const QByteArray &f = frames.first();
        QCOMPARE(quint8(f[0]), quint8(3));
        QCOMPARE(quint8(f[1]), quint8(FlagFirst | FlagLast));
        QCOMPARE(int(qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(f.constData() + 2))), m.payload.size());
        const QVector<Message> back = decodeAll(frames);
        QCOMPARE(back.size(), 1);
        QCOMPARE(back.first().payload, m.payload);
        QCOMPARE(back.first().id(), quint16(0x8000));
    }

    void fragmentsAndReassembles_data()
    {
        QTest::addColumn<bool>("encrypted");
        QTest::addColumn<bool>("byteByByte");
        QTest::newRow("plain") << false << false;
        QTest::newRow("encrypted") << true << false;
        QTest::newRow("encrypted, byte by byte") << true << true;
    }
    void fragmentsAndReassembles()
    {
        QFETCH(bool, encrypted);
        QFETCH(bool, byteByByte);
        Framer tx;
        tx.setEncrypt(fakeEncrypt);
        const Message m = message(1, 100000, encrypted);
        const QVector<QByteArray> frames = tx.encodeFrames(m);
        QVERIFY(frames.size() > 1);
        for (int i = 0; i < frames.size(); ++i) {
            const QByteArray &f = frames[i];
            // Mobis head units size their receive buffer to the stock phone's
            // largest frame and parse one frame per USB transfer.
            QVERIFY2(f.size() <= kMaxFrameSize, qPrintable(QString::number(f.size())));
            const quint8 flags = quint8(f[1]);
            QCOMPARE(bool(flags & FlagFirst), i == 0);
            QCOMPARE(bool(flags & FlagLast), i == frames.size() - 1);
            QCOMPARE(bool(flags & FlagEncrypted), encrypted);
            if (i == 0) // total length = plaintext size of the whole message
                QCOMPARE(int(qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(f.constData() + 4))),
                         m.payload.size());
        }
        const QVector<Message> back = decodeAll(frames, byteByByte);
        QCOMPARE(back.size(), 1);
        QCOMPARE(back.first().payload, m.payload);
        QCOMPARE(back.first().encrypted, encrypted);
    }

    // A USB transfer whose length is a multiple of the 512-byte max packet has
    // no short packet to end it; frames are sized to avoid that.
    void avoidsUsbPacketMultiples()
    {
        Framer tx;
        tx.setEncrypt(fakeEncrypt);
        for (bool encrypted : { false, true }) {
            for (int body = 400; body < 2200; ++body) {
                const QVector<QByteArray> frames = tx.encodeFrames(message(2, body, encrypted));
                for (const QByteArray &f : frames)
                    QVERIFY2(f.size() % kUsbMaxPacket != 0,
                             qPrintable(QStringLiteral("body %1 -> frame %2").arg(body).arg(f.size())));
                QCOMPARE(decodeAll(frames).value(0).payload, message(2, body, encrypted).payload);
            }
        }
    }

    // Control-channel messages that fit one frame are never fragmented (some
    // head units ignore fragmented ones); the USB writer ends them with a ZLP.
    void controlMessagesStayWhole()
    {
        Framer tx;
        for (int body = 400; body < 2200; ++body)
            QCOMPARE(tx.encodeFrames(message(0, body)).size(), 1);
        QVERIFY(fitsOneFrame(kMaxFramePayload));
        QVERIFY(!fitsOneFrame(kMaxFramePayload + 1));
    }

    void interleavedChannels()
    {
        Framer tx;
        const QVector<QByteArray> a = tx.encodeFrames(message(1, 40000));
        const QVector<QByteArray> b = tx.encodeFrames(message(2, 300));
        QVector<QByteArray> mixed;
        mixed << a[0] << b << a.mid(1);
        const QVector<Message> back = decodeAll(mixed);
        QCOMPARE(back.size(), 2);
        QCOMPARE(back[0].channel, quint8(2));
        QCOMPARE(back[1].channel, quint8(1));
        QCOMPARE(back[1].payload, message(1, 40000).payload);
    }

    void decryptFailureIsFatal()
    {
        Framer rx;
        rx.setDecrypt([](const QByteArray &, QByteArray &) { return false; });
        Message m = message(1, 10);
        m.encrypted = true;
        Framer tx;
        tx.setEncrypt(fakeEncrypt);
        QVERIFY(!rx.feed(tx.encode(m), [](const Message &) {}));
    }
};

QTEST_GUILESS_MAIN(TestFramer)
#include "test_framer.moc"
