#pragma once

#include <QString>

namespace carfish {

// Inspects the TLS credentials the user placed in phone storage. The private
// key is never bundled with the app; this only reads whatever PEM files the
// certPath/keyPath point at and reports whether they can be used.
struct CredentialInfo {
    bool certFound = false;
    bool keyFound = false;
    bool certValid = false;  // parsed as X.509
    bool keyValid = false;   // parsed as a private key
    bool match = false;      // key matches the certificate
    bool expired = false;
    bool notYetValid = false;
    bool googleRooted = false; // issuer is Google's automotive CA
    QString subject;
    QString issuer;
    QString notAfter;

    bool usable() const { return certValid && keyValid && match && !expired && !notYetValid; }

    // One line for the UI/log. Starts with "Ready" when usable, else "Problem:".
    QString summary(const QString &certPath, const QString &keyPath) const;
};

CredentialInfo inspectCredentials(const QString &certPath, const QString &keyPath);

// Creates a new self-signed identity: RSA-2048 key, X.509 v3 certificate with
// a random serial, subject = issuer = CN=commonName, valid from a day ago for
// 30 years, signed with SHA-256. Enough for open head units (OpenAuto / aasdk,
// Crankshaft, tools/), not for certified ones (docs/security.md). Writes PEM
// files; the key file is created owner-only (0600). Missing parent
// directories are created (0700). Returns false with *error on failure.
bool generateSelfSigned(const QString &certPath, const QString &keyPath,
                        const QString &commonName = QStringLiteral("carfish"),
                        QString *error = nullptr);

// Imports an identity the user obtained elsewhere and writes it out as the
// PEM pair Session::Config takes (certificate + chain, unencrypted key 0600):
//  * sourcePath ending in .p12 / .pfx: a PKCS#12 bundle, opened with password;
//  * anything else: PEM, the certificate (+ chain) in sourcePath and the key
//    in sourceKeyPath, or in sourcePath too when sourceKeyPath is empty. An
//    encrypted key takes password.
// Refuses a key that does not match the certificate and an expired
// certificate. Returns false with *error on failure.
bool importCredentials(const QString &sourcePath, const QString &sourceKeyPath,
                       const QString &password, const QString &certPath,
                       const QString &keyPath, QString *error = nullptr);

} // namespace carfish
