# Security and certificates

## TLS roles

AAP is encrypted with TLS 1.2 carried inside ENCAPSULATED_SSL control messages
([aap-session.md](aap-session.md)). The roles are inverted from what one might
expect:

* **The phone is the TLS server.** The stock phone uses
  `SSLContext("TLSv1.2")`, `setUseClientMode(false)` and
  `setNeedClientAuth(true)`, with platform default cipher suites. Head units
  negotiate ECDHE-RSA-AES256-GCM-SHA384 in practice.
* **The head unit is the TLS client** and presents a client certificate
  chaining to Google's "Google Automotive Link" root.

`Cryptor` (`include/carfish/cryptor.h`) runs OpenSSL over memory BIOs, so TLS
records never touch a socket; the session moves them in and out of AAP
messages. The library does not verify the head unit's certificate; for head
units older than protocol 1.6 it sends a CertificateRequest and accepts
whatever comes back, as Gearhead does.

## The certificate problem

The stock phone's trust store holds one anchor: the self-signed "Google
Automotive Link" root (RSA, serial `C14EE7A5A4544D42`, valid 2014-06-06 to
2044-06-05). It presents a leaf certificate issued by the same root
(subject O=CarService, RSA-2048, sha256RSA), with that root as the chain. The
private key is embedded, obfuscated, in the Android Auto app, and Google can
rotate the certificate through server-side flags.

**Certified head units verify the phone's certificate against that root.** A
phone-side implementation is accepted by them only with a certificate and key
that chain to it.

## What this project does and does not do

* It **never ships, extracts or embeds** Google's (or anyone's) key material.
  Do not submit code, documentation or tests that do.
* Applications load a PEM certificate chain and private key **the user
  supplies or the application generates** (`Session::Config::certPath` /
  `keyPath`). Whether and how a user obtains credentials a certified head unit
  accepts is their own legal question.
* `carfish::inspectCredentials()` tells the user, before connecting, whether
  the files exist, parse, match each other, are in their validity period and
  whether the certificate is issued by Google's automotive root — one readable
  line instead of a TLS error from the car.
* Open head units do not verify the phone: OpenAuto / aasdk, Crankshaft, most
  DIY units and the simulators in `tools/`. A self-signed certificate is enough
  for them, and the library makes one (`include/carfish/credentials.h`):

  ```cpp
  QString error;
  carfish::generateSelfSigned(certPath, keyPath, "My phone", &error);
  ```

  RSA-2048, X.509 v3, random 63-bit serial, subject = issuer = `CN=<name>`,
  valid from a day ago (a phone clock behind the car's) for 30 years, SHA-256
  signature; the key file is written `0600`, new directories `0700`.

## Importing an identity

`carfish::importCredentials(source, sourceKey, password, certPath, keyPath)`
takes what the user has and writes the plain PEM pair the session loads:

* a **PKCS#12** bundle (`.p12` / `.pfx`, by suffix) with its password — key,
  leaf and chain;
* **PEM**: certificate (+ chain) in `source`, key in `sourceKey` or in the same
  file when `sourceKey` is empty; an encrypted key takes the password.

It refuses a key that does not match the certificate and an expired
certificate. The key is written out unencrypted (`0600`), as `Cryptor` reads it
without a passphrase. OpenSSL 3 and later cannot read old RC2-encrypted PKCS#12
files without the legacy provider; re-export those with a current OpenSSL.

## Falling back between identities

`carfish::IdentityStore` (`include/carfish/identitystore.h`) keeps the
generated identity (`dir/identity/`) and at most one imported one
(`dir/identity-imported/`) in a directory the application owns, and hands out
the paths of the current one. An imported identity is tried first — it is there
because the generated one was refused — unless the generated one is the one
that last worked.

`Session::certificateRefused()` fires (just before `finished()`) when the head
unit

* answers AUTH_COMPLETE with an error status (e.g. −3),
* ends the TLS handshake with an alert about the certificate (bad certificate,
  unknown CA, expired, access denied, ...), or
* hangs up during the TLS handshake after TLS bytes were exchanged, which is
  how certified head units react to a certificate Google did not sign.

Only the head unit closing the link counts as hanging up. A handshake the
session gives up on itself is not a refusal: a Honda went quiet half way
through the handshake with a certificate it accepted a minute later, and
`Config::handshakeTimeoutMs` ends that session with nothing said about the
certificate. A cable pulled in the middle of the handshake still looks like a
hang-up.

The application then calls `IdentityStore::refused()`, which switches to the
other identity for the next connection, and `worked()` once a session reaches
the car (`Session::reachedCar()`), which persists the choice in
`dir/identity-choice`. With only the generated identity, `refused()` changes
nothing: the user has to import one the head unit accepts.

## MirrorLink

MirrorLink has no encryption and no authentication of its own: the
specification leaves both to the link (a USB cable) and mandates VNC security
type "None". What the library does about it:

* **The servers listen only on the address of the link to the car**
  (`MirrorLinkSession::Config::address`), never on all interfaces. Anyone who
  can reach that address can see the picture and send touches, so only run a
  session on a network that is the car's alone, as the USB network is.
* **SSDP searches are answered only from the car's /24.** The SSDP socket
  itself hears every interface.
* **Typed text is not logged** (`textInput()`).

Certification is MirrorLink's counterpart of the certificate problem above. A
head unit shows an application while driving only if it is certified: the phone
proves its software with a device key whose certificate chains to the CCC
(device attestation, DAP), and applications carry CCC-issued certificates. The
CCC has wound down. This project **ships, extracts and embeds no CCC or
manufacturer key or certificate**, answers attestation requests truthfully with
"not available", claims no application certificate, and does nothing to get
around the car's driving lock. The consequence is the one the specification
intends: the picture is shown while parked and hidden while driving. Do not
submit code that fakes attestation or certification.

### The opt-in `claimCertified` flag

`MirrorLinkSession::Config::claimCertified` (off by default) changes what the
phone *says* about itself where the state is self-reported: the certified
trust level (`0x00A0`) in the application list and the VNC context, and "true"
to the certification queries (`GetAppCertificationStatus`,
`GetCertifiedApplicationsList`). It embeds no key material and forges nothing
cryptographic: device attestation still answers "not available", the
application list is still unsigned, and a head unit that verifies any of that
is not fooled by the flag.

`Config::appCertificate` (empty by default) is the operator's own answer to
`GetApplicationCertificateInfo`, sent as it is: for a head unit on a test bench
that was set up to trust that certificate. The library makes no certificate and
holds no key; a head unit that checks the CCC's signature rejects anything
else, so the field does nothing on a car as it left the factory.

What the flag does is lift a head unit's driving lock — a distraction-safety
feature — on a car its operator connects. That is the operator's decision
about their own vehicle, made with open eyes; the flag exists so the decision
does not require patching the library, and it stays off unless the application
sets it. The rule above stands for the library's default behaviour and for
contributions: nothing fake is shipped, enabled, or default-on.

## The root helper

The privileged helper ([dbus-helper.md](dbus-helper.md)) exposes a few fixed
jobs on the system bus: joining the car's WiFi (plus routing), switching the USB
gadget to an Android Auto accessory, and switching it to MirrorLink's network
(with its address and DHCP server). It runs no commands supplied by callers.

Who may call it is up to the application's packaging: the D-Bus policy should
admit only root and the device user, and `setCallerCheck()` lets the helper
look at the calling process too. The library installs no check of its own.
Checking the caller's executable, as Carfish does, keeps other applications
out, but it is a hurdle rather than a boundary: a process of the same user can
make that executable run code of its own (`LD_PRELOAD`, a debugger).

## Logs and privacy

Session logs can contain the car's Bluetooth address, the name of its WiFi
access point and the IP addresses involved, and (in applications) GPS
positions. Keep
them on the device; scrub them before sharing ([CONTRIBUTING.md](../CONTRIBUTING.md)).
The library never logs the WiFi passphrase.
