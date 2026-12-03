#include "carfish/credentials.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <sys/stat.h>

#include <ctime>
#include <memory>
#include <vector>

namespace carfish {

// const-correct for OpenSSL 4 (getters return const) while still building
// against the device's older OpenSSL, whose get_index_by_NID takes non-const.
static QString nameField(const X509_NAME *name, int nid)
{
    if (!name)
        return QString();
    const int i = X509_NAME_get_index_by_NID(const_cast<X509_NAME *>(name), nid, -1);
    if (i < 0)
        return QString();
    const X509_NAME_ENTRY *e = X509_NAME_get_entry(name, i);
    const ASN1_STRING *d = X509_NAME_ENTRY_get_data(e);
    unsigned char *utf8 = nullptr;
    const int len = ASN1_STRING_to_UTF8(&utf8, d);
    QString s = len > 0 ? QString::fromUtf8(reinterpret_cast<char *>(utf8), len) : QString();
    if (utf8)
        OPENSSL_free(utf8);
    return s;
}

static QString nameOneline(const X509_NAME *name)
{
    const QString cn = nameField(name, NID_commonName);
    const QString o = nameField(name, NID_organizationName);
    if (!cn.isEmpty() && !o.isEmpty())
        return cn + QStringLiteral(" (") + o + QLatin1Char(')');
    return cn.isEmpty() ? o : cn;
}

static QString asn1TimeString(const ASN1_TIME *t)
{
    if (!t)
        return QString();
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio)
        return QString();
    QString out;
    if (ASN1_TIME_print(bio, t)) {
        char *data = nullptr;
        const long n = BIO_get_mem_data(bio, &data);
        if (n > 0)
            out = QString::fromLatin1(data, int(n));
    }
    BIO_free(bio);
    return out;
}

CredentialInfo inspectCredentials(const QString &certPath, const QString &keyPath)
{
    CredentialInfo info;

    info.certFound = QFileInfo::exists(certPath);
    info.keyFound = QFileInfo::exists(keyPath);

    X509 *cert = nullptr;
    EVP_PKEY *key = nullptr;

    if (info.certFound) {
        if (BIO *bio = BIO_new_file(certPath.toLocal8Bit().constData(), "r")) {
            cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
            BIO_free(bio);
        }
        if (cert) {
            info.certValid = true;
            info.subject = nameOneline(X509_get_subject_name(cert));
            info.issuer = nameOneline(X509_get_issuer_name(cert));
            info.googleRooted =
                nameField(X509_get_issuer_name(cert), NID_organizationName)
                    .contains(QStringLiteral("Google Automotive Link"), Qt::CaseInsensitive);

            const ASN1_TIME *na = X509_get0_notAfter(cert);
            const ASN1_TIME *nb = X509_get0_notBefore(cert);
            info.notAfter = asn1TimeString(na);
            info.expired = na && X509_cmp_current_time(na) < 0;
            info.notYetValid = nb && X509_cmp_current_time(nb) > 0;
        }
    }

    if (info.keyFound) {
        if (BIO *bio = BIO_new_file(keyPath.toLocal8Bit().constData(), "r")) {
            key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
            BIO_free(bio);
        }
        info.keyValid = key != nullptr;
    }

    if (cert && key)
        info.match = X509_check_private_key(cert, key) == 1;

    if (cert)
        X509_free(cert);
    if (key)
        EVP_PKEY_free(key);

    return info;
}

// ------------------------------------------------- generation and import
// Ported from Autosail's aap/Identity.cpp, using only APIs that exist from
// OpenSSL 1.1.1 to 4.x (EVP_PKEY_CTX keygen rather than EVP_RSA_gen or the
// deprecated RSA_* functions).

namespace {

struct X509Deleter { void operator()(X509 *x) const { X509_free(x); } };
struct PkeyDeleter { void operator()(EVP_PKEY *k) const { EVP_PKEY_free(k); } };
struct BioDeleter { void operator()(BIO *b) const { BIO_free(b); } };
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;

struct Identity {
    X509Ptr cert;
    std::vector<X509Ptr> chain;
    PkeyPtr key;
};

bool setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
    return false;
}

QString sslError()
{
    const unsigned long e = ERR_get_error();
    ERR_clear_error();
    if (!e)
        return QString();
    char buf[256] = {0};
    ERR_error_string_n(e, buf, sizeof buf);
    return QString::fromLatin1(buf);
}

QByteArray bioBytes(BIO *bio)
{
    char *data = nullptr;
    const long n = BIO_get_mem_data(bio, &data);
    return n > 0 ? QByteArray(data, int(n)) : QByteArray();
}

bool makeDir(const QString &dir, QString *error)
{
    if (dir.isEmpty() || QFileInfo(dir).isDir())
        return true;
    if (!QDir().mkpath(dir))
        return setError(error, QStringLiteral("cannot create %1").arg(dir));
    QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return true;
}

// Atomically replaces path with data; secret files are never readable by
// others, not even between creation and chmod.
bool writeFile(const QString &path, const QByteArray &data, bool secret, QString *error)
{
    if (!makeDir(QFileInfo(path).absolutePath(), error))
        return false;
    // QSaveFile gives its temporary file the permissions of the file it
    // replaces: tighten a key that was readable by others first.
    if (secret && QFileInfo::exists(path))
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);
    const mode_t oldMask = secret ? umask(077) : 0;
    QSaveFile f(path);
    const bool opened = f.open(QIODevice::WriteOnly);
    if (secret)
        umask(oldMask);
    if (!opened)
        return setError(error, QStringLiteral("cannot write %1: %2").arg(path, f.errorString()));
    f.write(data);
    if (!f.commit())
        return setError(error, QStringLiteral("cannot write %1: %2").arg(path, f.errorString()));
    if (secret)
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

bool savePem(const Identity &id, const QString &certPath, const QString &keyPath, QString *error)
{
    BioPtr certBio(BIO_new(BIO_s_mem()));
    BioPtr keyBio(BIO_new(BIO_s_mem()));
    if (!certBio || !keyBio || !PEM_write_bio_X509(certBio.get(), id.cert.get()))
        return setError(error, QStringLiteral("cannot encode the certificate: %1").arg(sslError()));
    for (const X509Ptr &c : id.chain)
        PEM_write_bio_X509(certBio.get(), c.get());
    if (!PEM_write_bio_PrivateKey(keyBio.get(), id.key.get(), nullptr, nullptr, 0, nullptr, nullptr))
        return setError(error, QStringLiteral("cannot encode the key: %1").arg(sslError()));
    // Key first: a certificate without its key would look like a half import.
    return writeFile(keyPath, bioBytes(keyBio.get()), true, error)
            && writeFile(certPath, bioBytes(certBio.get()), false, error);
}

bool readFile(const QString &path, QByteArray &out, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return setError(error, QStringLiteral("cannot open %1").arg(path));
    out = f.readAll();
    if (out.isEmpty())
        return setError(error, QStringLiteral("%1 is empty").arg(path));
    return true;
}

bool loadPem(Identity &id, const QString &certPath, const QString &keyPath, const QString &password,
             QString *error)
{
    QByteArray certData;
    if (!readFile(certPath, certData, error))
        return false;
    BioPtr bio(BIO_new_mem_buf(certData.constData(), certData.size()));
    id.cert.reset(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
    while (X509 *c = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr))
        id.chain.emplace_back(c);
    ERR_clear_error(); // reading past the last certificate leaves an error behind
    if (!id.cert)
        return setError(error, QStringLiteral("no PEM certificate in %1").arg(certPath));

    QByteArray keyData = certData;
    if (keyPath != certPath && !readFile(keyPath, keyData, error))
        return false;
    bio.reset(BIO_new_mem_buf(keyData.constData(), keyData.size()));
    // With no callback OpenSSL takes u as the passphrase; never null, or an
    // encrypted key would make it prompt on the terminal.
    QByteArray pass = password.toUtf8();
    id.key.reset(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, pass.data()));
    if (!id.key) {
        ERR_clear_error();
        return setError(error, password.isEmpty()
                ? QStringLiteral("no usable private key in %1 (encrypted? give its password)").arg(keyPath)
                : QStringLiteral("no usable private key in %1 (wrong password?)").arg(keyPath));
    }
    return true;
}

bool loadPkcs12(Identity &id, const QString &path, const QString &password, QString *error)
{
    QByteArray data;
    if (!readFile(path, data, error))
        return false;
    BioPtr bio(BIO_new_mem_buf(data.constData(), data.size()));
    PKCS12 *p12 = d2i_PKCS12_bio(bio.get(), nullptr);
    if (!p12) {
        ERR_clear_error();
        return setError(error, QStringLiteral("%1 is not a PKCS#12 file").arg(path));
    }
    EVP_PKEY *key = nullptr;
    X509 *cert = nullptr;
    STACK_OF(X509) *ca = nullptr;
    const QByteArray pass = password.toUtf8();
    const int ok = PKCS12_parse(p12, pass.constData(), &key, &cert, &ca);
    PKCS12_free(p12);
    id.key.reset(key);
    id.cert.reset(cert);
    for (int i = 0; ca && i < sk_X509_num(ca); ++i)
        id.chain.emplace_back(sk_X509_value(ca, i));
    if (ca)
        sk_X509_free(ca); // the certificates now belong to id
    if (ok != 1) {
        ERR_clear_error();
        return setError(error, QStringLiteral("cannot open %1: wrong password, or a legacy (RC2) "
                                              "bundle this OpenSSL cannot read").arg(path));
    }
    if (!id.cert || !id.key)
        return setError(error, QStringLiteral("%1 holds no certificate with its key").arg(path));
    return true;
}

} // namespace

bool generateSelfSigned(const QString &certPath, const QString &keyPath, const QString &commonName,
                        QString *error)
{
    Identity id;
    {
        EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
        EVP_PKEY *key = nullptr;
        const bool ok = ctx && EVP_PKEY_keygen_init(ctx) > 0
                && EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) > 0
                && EVP_PKEY_keygen(ctx, &key) > 0;
        EVP_PKEY_CTX_free(ctx);
        id.key.reset(key);
        if (!ok || !key)
            return setError(error, QStringLiteral("RSA key generation failed: %1").arg(sslError()));
    }

    id.cert.reset(X509_new());
    X509 *x = id.cert.get();
    if (!x)
        return setError(error, QStringLiteral("out of memory"));
    X509_set_version(x, 2); // v3, no extensions (as AARE's SelfSignedCertificate)
    BIGNUM *serial = BN_new();
    const bool serialOk = serial && BN_rand(serial, 63, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY)
            && BN_add_word(serial, 1) && BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(x));
    BN_free(serial);
    if (!serialOk)
        return setError(error, QStringLiteral("cannot make a serial number: %1").arg(sslError()));
    // A day early, so a phone whose clock is behind the car's still works.
    X509_gmtime_adj(X509_getm_notBefore(x), -24L * 3600);
    X509_time_adj_ex(X509_getm_notAfter(x), 30 * 365, 0, nullptr);
    X509_NAME *name = X509_NAME_new();
    const QByteArray cn = (commonName.isEmpty() ? QStringLiteral("carfish") : commonName).toUtf8();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
                               reinterpret_cast<const unsigned char *>(cn.constData()), -1, -1, 0);
    X509_set_subject_name(x, name);
    X509_set_issuer_name(x, name); // self-signed
    X509_NAME_free(name);
    X509_set_pubkey(x, id.key.get());
    if (!X509_sign(x, id.key.get(), EVP_sha256()))
        return setError(error, QStringLiteral("certificate signing failed: %1").arg(sslError()));

    return savePem(id, certPath, keyPath, error);
}

bool importCredentials(const QString &sourcePath, const QString &sourceKeyPath, const QString &password,
                       const QString &certPath, const QString &keyPath, QString *error)
{
    Identity id;
    const QString suffix = QFileInfo(sourcePath).suffix().toLower();
    const bool ok = suffix == QLatin1String("p12") || suffix == QLatin1String("pfx")
            ? loadPkcs12(id, sourcePath, password, error)
            : loadPem(id, sourcePath, sourceKeyPath.isEmpty() ? sourcePath : sourceKeyPath, password, error);
    if (!ok)
        return false;
    if (X509_check_private_key(id.cert.get(), id.key.get()) != 1) {
        ERR_clear_error();
        return setError(error, QStringLiteral("the private key does not match the certificate"));
    }
    const ASN1_TIME *notAfter = X509_get0_notAfter(id.cert.get());
    if (notAfter && ASN1_TIME_cmp_time_t(notAfter, std::time(nullptr)) < 0)
        return setError(error, QStringLiteral("the certificate expired (%1)").arg(asn1TimeString(notAfter)));
    return savePem(id, certPath, keyPath, error);
}

QString CredentialInfo::summary(const QString &certPath, const QString &keyPath) const
{
    if (!certFound)
        return QStringLiteral("Problem: no certificate at %1 — place your PEM there.").arg(certPath);
    if (!certValid)
        return QStringLiteral("Problem: %1 is not a valid PEM certificate.").arg(certPath);
    if (!keyFound)
        return QStringLiteral("Problem: no private key at %1 — place your PEM key there.").arg(keyPath);
    if (!keyValid)
        return QStringLiteral("Problem: %1 is not a valid PEM private key.").arg(keyPath);
    if (!match)
        return QStringLiteral("Problem: the private key does not match the certificate.");
    if (notYetValid)
        return QStringLiteral("Problem: the certificate is not valid yet.");
    if (expired)
        return QStringLiteral("Problem: the certificate expired (%1).").arg(notAfter);

    const QString kind = googleRooted
            ? QStringLiteral("Google-rooted")
            : QStringLiteral("self-signed/other (OK for open head units)");
    return QStringLiteral("Ready — %1 cert, subject %2, expires %3.")
            .arg(kind, subject.isEmpty() ? QStringLiteral("?") : subject,
                 notAfter.isEmpty() ? QStringLiteral("?") : notAfter);
}

} // namespace carfish
