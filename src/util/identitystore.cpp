#include "carfish/identitystore.h"

#include "carfish/credentials.h"

#include <QDir>
#include <QFile>
#include <QSaveFile>

namespace carfish {

IdentityStore::IdentityStore(const QString &dir, QObject *parent)
    : QObject(parent)
    , m_dir(dir)
{
}

QString IdentityStore::kindName(Kind kind)
{
    return kind == Imported ? QStringLiteral("imported") : QStringLiteral("generated");
}

QString IdentityStore::certPath(Kind kind) const
{
    return m_dir + (kind == Imported ? QStringLiteral("/identity-imported/cert.pem")
                                     : QStringLiteral("/identity/cert.pem"));
}

QString IdentityStore::keyPath(Kind kind) const
{
    return m_dir + (kind == Imported ? QStringLiteral("/identity-imported/key.pem")
                                     : QStringLiteral("/identity/key.pem"));
}

QString IdentityStore::choiceFile() const
{
    return m_dir + QStringLiteral("/identity-choice");
}

void IdentityStore::saveChoice(const QString &choice)
{
    if (choice.isEmpty()) {
        QFile::remove(choiceFile());
        return;
    }
    QDir().mkpath(m_dir);
    QSaveFile f(choiceFile());
    if (f.open(QIODevice::WriteOnly)) {
        f.write(choice.toLatin1() + '\n');
        f.commit();
    }
}

bool IdentityStore::load(const QString &commonName, QString *error)
{
    const CredentialInfo generated = inspectCredentials(certPath(Generated), keyPath(Generated));
    if (!generated.usable()) {
        if (generated.certFound || generated.keyFound)
            emit log(tr("the generated phone certificate is unusable (%1); making a new one")
                         .arg(generated.summary(certPath(Generated), keyPath(Generated))));
        QString why;
        if (!generateSelfSigned(certPath(Generated), keyPath(Generated), commonName, &why)) {
            if (error)
                *error = tr("cannot generate a phone certificate: %1").arg(why);
            return false;
        }
        emit log(tr("generated a self-signed phone certificate in %1").arg(certPath(Generated)));
    }

    const CredentialInfo imported = inspectCredentials(certPath(Imported), keyPath(Imported));
    m_hasImported = imported.usable();
    if (!m_hasImported && (imported.certFound || imported.keyFound))
        emit log(tr("ignoring the imported phone certificate: %1")
                     .arg(imported.summary(certPath(Imported), keyPath(Imported))));

    QFile f(choiceFile());
    const QString choice = f.open(QIODevice::ReadOnly) ? QString::fromLatin1(f.readAll()).trimmed() : QString();
    m_useImported = m_hasImported && choice != kindName(Generated);
    emit log(tr("phone certificate: %1").arg(kindName(current())));
    return true;
}

bool IdentityStore::refused()
{
    const Kind was = current();
    if (m_hasImported)
        m_useImported = !m_useImported;
    if (current() == was) {
        emit log(tr("the head unit refused the phone certificate; import one it accepts"));
        return false;
    }
    emit log(tr("the head unit refused the %1 phone certificate; the next connection tries the %2 one")
                 .arg(kindName(was), kindName(current())));
    return true;
}

void IdentityStore::worked()
{
    saveChoice(kindName(current()));
}

bool IdentityStore::import(const QString &sourcePath, const QString &sourceKeyPath, const QString &password,
                           QString *error)
{
    QString why;
    if (!importCredentials(sourcePath, sourceKeyPath, password, certPath(Imported), keyPath(Imported), &why)) {
        if (error)
            *error = why;
        return false;
    }
    m_hasImported = true;
    m_useImported = true;
    saveChoice(QString());
    const CredentialInfo info = inspectCredentials(certPath(Imported), keyPath(Imported));
    emit log(tr("imported phone certificate: %1").arg(info.summary(certPath(Imported), keyPath(Imported))));
    return true;
}

void IdentityStore::removeImported()
{
    QFile::remove(keyPath(Imported));
    QFile::remove(certPath(Imported));
    m_hasImported = false;
    m_useImported = false;
    saveChoice(QString());
}

} // namespace carfish
