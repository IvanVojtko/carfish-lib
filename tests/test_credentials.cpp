// Phone identities: generation, import and the fallback between the generated
// and the imported one (see docs/security.md).
#include <carfish/credentials.h>
#include <carfish/identitystore.h>

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include <openssl/evp.h>
#include <openssl/opensslv.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/x509.h>

#include <sys/stat.h>

#include <ctime>

using namespace carfish;

namespace {

struct Loaded {
    X509 *cert = nullptr;
    EVP_PKEY *key = nullptr;
    ~Loaded()
    {
        X509_free(cert);
        EVP_PKEY_free(key);
    }
};

bool load(Loaded &l, const QString &certPath, const QString &keyPath)
{
    if (FILE *f = std::fopen(QFile::encodeName(certPath).constData(), "r")) {
        l.cert = PEM_read_X509(f, nullptr, nullptr, nullptr);
        std::fclose(f);
    }
    if (FILE *f = std::fopen(QFile::encodeName(keyPath).constData(), "r")) {
        l.key = PEM_read_PrivateKey(f, nullptr, nullptr, const_cast<char *>(""));
        std::fclose(f);
    }
    return l.cert && l.key;
}

QByteArray fingerprint(const QString &certPath)
{
    Loaded l;
    if (FILE *f = std::fopen(QFile::encodeName(certPath).constData(), "r")) {
        l.cert = PEM_read_X509(f, nullptr, nullptr, nullptr);
        std::fclose(f);
    }
    if (!l.cert)
        return QByteArray();
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    X509_digest(l.cert, EVP_sha256(), md, &len);
    return QByteArray(reinterpret_cast<char *>(md), int(len)).toHex();
}

} // namespace

class TestCredentials : public QObject
{
    Q_OBJECT
private slots:
    void generatedIsUsable();
    void pkcs12Import();
    void encryptedPemImport();
    void importRefusesMismatchedKey();
    void storeFallsBack();
};

void TestCredentials::generatedIsUsable()
{
    QTemporaryDir dir;
    const QString cert = dir.path() + "/sub/cert.pem", key = dir.path() + "/sub/key.pem";
    QString error;
    QVERIFY2(generateSelfSigned(cert, key, QStringLiteral("Test phone"), &error), qPrintable(error));

    const CredentialInfo info = inspectCredentials(cert, key);
    QVERIFY2(info.usable(), qPrintable(info.summary(cert, key)));
    QVERIFY(!info.googleRooted);
    QCOMPARE(info.subject, QStringLiteral("Test phone"));
    QCOMPARE(info.issuer, QStringLiteral("Test phone"));
    QVERIFY(info.summary(cert, key).startsWith(QStringLiteral("Ready")));

    struct stat st;
    QCOMPARE(::stat(QFile::encodeName(key).constData(), &st), 0);
    QCOMPARE(int(st.st_mode & 0777), 0600);
    QCOMPARE(::stat(QFile::encodeName(dir.path() + "/sub").constData(), &st), 0);
    QCOMPARE(int(st.st_mode & 0777), 0700);

    Loaded l;
    QVERIFY(load(l, cert, key));
    QCOMPARE(X509_get_version(l.cert), 2L); // v3
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    QCOMPARE(EVP_PKEY_get_bits(l.key), 2048);
#else
    QCOMPARE(EVP_PKEY_bits(l.key), 2048);
#endif
    // Valid for about 30 years, from a day ago.
    QVERIFY(ASN1_TIME_cmp_time_t(X509_get0_notBefore(l.cert), std::time(nullptr)) < 0);
    int days = 0, secs = 0;
    QVERIFY(ASN1_TIME_diff(&days, &secs, X509_get0_notBefore(l.cert), X509_get0_notAfter(l.cert)));
    QVERIFY(days >= 30 * 365);

    // Each identity is new.
    const QString cert2 = dir.path() + "/cert2.pem", key2 = dir.path() + "/key2.pem";
    QVERIFY(generateSelfSigned(cert2, key2));
    QVERIFY(fingerprint(cert) != fingerprint(cert2));
}

void TestCredentials::pkcs12Import()
{
    QTemporaryDir dir;
    const QString cert = dir.path() + "/gen-cert.pem", key = dir.path() + "/gen-key.pem";
    QVERIFY(generateSelfSigned(cert, key, QStringLiteral("CarService")));
    Loaded l;
    QVERIFY(load(l, cert, key));

    const QString p12 = dir.path() + "/pair.p12";
    PKCS12 *bundle = PKCS12_create("secret", "pair", l.key, l.cert, nullptr, 0, 0, 0, 0, 0);
    QVERIFY(bundle);
    FILE *f = std::fopen(QFile::encodeName(p12).constData(), "wb");
    QVERIFY(f);
    i2d_PKCS12_fp(f, bundle);
    std::fclose(f);
    PKCS12_free(bundle);

    const QString outCert = dir.path() + "/out/cert.pem", outKey = dir.path() + "/out/key.pem";
    QString error;
    QVERIFY(!importCredentials(p12, QString(), QStringLiteral("wrong"), outCert, outKey, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!QFile::exists(outKey));

    QVERIFY2(importCredentials(p12, QString(), QStringLiteral("secret"), outCert, outKey, &error),
             qPrintable(error));
    QVERIFY(inspectCredentials(outCert, outKey).usable());
    QCOMPARE(fingerprint(outCert), fingerprint(cert));
}

void TestCredentials::encryptedPemImport()
{
    QTemporaryDir dir;
    const QString cert = dir.path() + "/gen-cert.pem", key = dir.path() + "/gen-key.pem";
    QVERIFY(generateSelfSigned(cert, key));
    Loaded l;
    QVERIFY(load(l, cert, key));

    // One PEM file holding the certificate and an encrypted key.
    const QString pem = dir.path() + "/pair.pem";
    FILE *f = std::fopen(QFile::encodeName(pem).constData(), "w");
    QVERIFY(f);
    PEM_write_X509(f, l.cert);
    PEM_write_PrivateKey(f, l.key, EVP_aes_256_cbc(), nullptr, 0, nullptr, const_cast<char *>("secret"));
    std::fclose(f);

    const QString outCert = dir.path() + "/out/cert.pem", outKey = dir.path() + "/out/key.pem";
    QString error;
    QVERIFY(!importCredentials(pem, QString(), QString(), outCert, outKey, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!importCredentials(pem, QString(), QStringLiteral("nope"), outCert, outKey, &error));

    QVERIFY2(importCredentials(pem, QString(), QStringLiteral("secret"), outCert, outKey, &error),
             qPrintable(error));
    QVERIFY(inspectCredentials(outCert, outKey).usable()); // written unencrypted
    QCOMPARE(fingerprint(outCert), fingerprint(cert));

    // Separate certificate and plain key files.
    const QString out2Cert = dir.path() + "/out2/cert.pem", out2Key = dir.path() + "/out2/key.pem";
    QVERIFY2(importCredentials(cert, key, QString(), out2Cert, out2Key, &error), qPrintable(error));
    QVERIFY(inspectCredentials(out2Cert, out2Key).usable());
}

void TestCredentials::importRefusesMismatchedKey()
{
    QTemporaryDir dir;
    QVERIFY(generateSelfSigned(dir.path() + "/a-cert.pem", dir.path() + "/a-key.pem"));
    QVERIFY(generateSelfSigned(dir.path() + "/b-cert.pem", dir.path() + "/b-key.pem"));
    QString error;
    QVERIFY(!importCredentials(dir.path() + "/a-cert.pem", dir.path() + "/b-key.pem", QString(),
                               dir.path() + "/out/cert.pem", dir.path() + "/out/key.pem", &error));
    QVERIFY(error.contains(QStringLiteral("does not match")));
}

void TestCredentials::storeFallsBack()
{
    QTemporaryDir dir;
    const QString root = dir.path() + "/store";
    QString error;
    {
        IdentityStore store(root);
        QVERIFY2(store.load(QStringLiteral("Test phone"), &error), qPrintable(error));
        QCOMPARE(store.current(), IdentityStore::Generated);
        QVERIFY(!store.hasImported());
        QVERIFY(inspectCredentials(store.currentCertPath(), store.currentKeyPath()).usable());
        QVERIFY(!store.refused()); // nothing to fall back to
        QCOMPARE(store.current(), IdentityStore::Generated);
    }
    const QByteArray generated = fingerprint(root + "/identity/cert.pem");
    QVERIFY(!generated.isEmpty());

    QVERIFY(generateSelfSigned(dir.path() + "/other-cert.pem", dir.path() + "/other-key.pem"));
    {
        IdentityStore store(root);
        QVERIFY(store.load());
        QCOMPARE(fingerprint(store.currentCertPath()), generated); // kept, not regenerated
        QVERIFY(store.import(dir.path() + "/other-cert.pem", dir.path() + "/other-key.pem", QString(), &error));
        // An import is tried first, then the generated one, then the import again.
        QCOMPARE(store.current(), IdentityStore::Imported);
        QVERIFY(store.refused());
        QCOMPARE(store.current(), IdentityStore::Generated);
        QCOMPARE(store.currentCertPath(), root + "/identity/cert.pem");
        QVERIFY(store.refused());
        QCOMPARE(store.current(), IdentityStore::Imported);
        QVERIFY(store.refused());
        store.worked(); // the generated one reached the car
    }
    {
        IdentityStore store(root);
        QVERIFY(store.load());
        QVERIFY(store.hasImported());
        QCOMPARE(store.current(), IdentityStore::Generated); // remembered
        QVERIFY(store.refused());
        QCOMPARE(store.current(), IdentityStore::Imported);
        store.worked();
    }
    {
        IdentityStore store(root);
        QVERIFY(store.load());
        QCOMPARE(store.current(), IdentityStore::Imported);
        store.removeImported();
        QCOMPARE(store.current(), IdentityStore::Generated);
        QVERIFY(!QFile::exists(root + "/identity-imported/key.pem"));
    }
}

QTEST_GUILESS_MAIN(TestCredentials)
#include "test_credentials.moc"
