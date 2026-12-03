#pragma once

#include <QObject>
#include <QString>

namespace carfish {

// The phone's TLS identities, kept in a directory the application chooses
// (e.g. QStandardPaths::AppDataLocation):
//   dir/identity/{cert,key}.pem           generated self-signed, created on load()
//   dir/identity-imported/{cert,key}.pem  one the user imported (import())
//   dir/identity-choice                   "generated" or "imported": the one that last worked
// currentCertPath()/currentKeyPath() go into Session::Config. When the head
// unit refuses the current one (Session::certificateRefused()), call refused():
// the next session tries the other. When a session reaches the car, call
// worked() so the choice survives a restart.
//
// An imported identity is there because head units refused the generated one,
// so it is tried first unless the generated one is the one that last worked.
// Ported from Autosail's src/service/Certificates.cpp.
class IdentityStore : public QObject
{
    Q_OBJECT
public:
    enum Kind { Generated, Imported };
    Q_ENUM(Kind)

    explicit IdentityStore(const QString &dir, QObject *parent = nullptr);

    // Creates the generated identity if it is missing or unusable (CN =
    // commonName) and picks up a usable imported one. False with *error when
    // no identity could be made.
    bool load(const QString &commonName = QStringLiteral("carfish"), QString *error = nullptr);

    Kind current() const { return m_useImported && m_hasImported ? Imported : Generated; }
    QString currentCertPath() const { return certPath(current()); }
    QString currentKeyPath() const { return keyPath(current()); }
    QString certPath(Kind kind) const;
    QString keyPath(Kind kind) const;
    bool hasImported() const { return m_hasImported; }
    static QString kindName(Kind kind);

    // The head unit refused current(): switch to the other identity, if there
    // is one. Returns whether current() changed. Not persisted.
    bool refused();
    // current() got a session to the car: remember it for the next start.
    void worked();

    // Imports with carfish::importCredentials() (PKCS#12 by .p12/.pfx suffix,
    // else PEM; password for either) and makes it current. False with *error.
    bool import(const QString &sourcePath, const QString &sourceKeyPath, const QString &password,
                QString *error = nullptr);
    void removeImported();

signals:
    void log(const QString &line);

private:
    QString choiceFile() const;
    void saveChoice(const QString &choice);

    QString m_dir;
    bool m_hasImported = false;
    bool m_useImported = false;
};

} // namespace carfish
