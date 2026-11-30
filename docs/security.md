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
  supplies** (`Session::Config::certPath` / `keyPath`). Whether and how a user
  obtains credentials a certified head unit accepts is their own legal
  question.
* `carfish::inspectCredentials()` tells the user, before connecting, whether
  the files exist, parse, match each other, are in their validity period and
  whether the certificate is issued by Google's automotive root — one readable
  line instead of a TLS error from the car.
* Open head units do not verify the phone: OpenAuto / aasdk, Crankshaft, most
  DIY units and the simulators in `tools/`. A self-signed certificate is enough
  for them:

  ```sh
  openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/CN=carfish" \
      -keyout phone-key.pem -out phone-cert.pem
  ```

## The root helper

The privileged helper ([dbus-helper.md](dbus-helper.md)) exposes two fixed jobs
on the system bus: joining the car's WiFi (plus routing) and switching the USB
gadget. It runs no commands supplied by callers. It does **not** currently
check who calls it: any local process allowed by the D-Bus policy can ask it to
join a WiFi network or switch the gadget. On a single-user phone that is
acceptable; restricting callers is planned ([#44](https://github.com/IvanVojtko/carfish-lib/issues/44)).

## Logs and privacy

Session logs can contain the car's Bluetooth address, the name of its WiFi
access point and the IP addresses involved, and (in applications) GPS
positions. Keep
them on the device; scrub them before sharing ([CONTRIBUTING.md](../CONTRIBUTING.md)).
The library never logs the WiFi passphrase.
