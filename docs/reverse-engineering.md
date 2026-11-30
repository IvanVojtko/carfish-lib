# Reverse-engineering notes

How the protocol knowledge in these pages was obtained, and where to look when
extending it. No Google code, certificates or keys belong in this repository:
analyse locally and describe behaviour in your own words.

## Method

The reference is **Android Auto 18.0.664204-release**
(`com.google.android.projection.gearhead`, arm64). `jadx` decompiles
`base.apk`; `apktool` decodes the manifest and resources. The protobuf-lite
message classes are obfuscated, but their field tables (`newMessageInfo`) give
field numbers and types, from which `proto/aap.proto` and
`proto/wireless.proto` were rebuilt. Enum-typed fields are declared `int32`
there so unknown values survive parsing.

The protocol stack lives inside the Android Auto APK itself, not only in Play
Services: `com.google.android.gms.carsetup.*` (connection setup, USB helper),
`com.google.android.gms.car.senderprotocol.*` plus obfuscated `s*` classes
(framer, channels, TLS), a newer duplicate "senderlib" stack in `j*` classes,
and `com.google.android.apps.auto.wireless.*` (Bluetooth / WiFi bootstrap).

Where to look in that build (obfuscated names change with every release, so
use them only as a starting point and find the same code by strings and
structure in other versions):

| Area | Classes in 18.0 |
|---|---|
| USB accessory open | `gms/carsetup/setup/UsbConnectionHelper`, `CarSetupServiceImpl` |
| Framer TX / RX / reader thread | `[sis]` / `[sir]` / `[siq]`, settings `[sin]`, `[sio]` |
| Channel object, channel open | `gms/car/senderprotocol/Channel`, `[sia]` |
| Control endpoint (version, TLS, discovery) | `[sih]`; newer `[jnb]` |
| TLS engine wrapper, trust store | `[skg]`, `[ske]`, `[skd]`; newer `[jpa]` |
| Message id enums | `[tff]`, input `[sal]`, sensors `[san]` |
| Video / audio senders | `[jrm]`, `[jqn]`, `[jib]`, `[jjb]`, `[jpj]`, `[jcw]` |
| Wireless setup (WPP) | `[pva]`, `[pum]`, `[pvv]`, `[otv]`, `[pmy]`, `[prq]`, `[sql]` |
| Cluster navigation relay | `[iwv]` |
| Media playback status | `[jja]`, `[jnv]` |

Field behaviour of real head units comes from logs of real cars and from the
open-source projects credited in the README (F-Auto's research notes and
car-specific forks were especially helpful for strict OEM head units).

## Open questions

* ServiceDiscoveryResponse fields 11 and 13–15, Service fields 15–18.
* START field 3 semantics beyond "2 = ackless".
* VideoConfig fields 6 (additional decoder depth) and 8 (pixel aspect ratio)
  on real head units, and the UiConfig insets (field 11).
* Whether head units still send ACKs in ackless mode (the library never blocks
  on them for HU ≥ 6.0).
* The end-of-route message sequence Google Maps uses for the cluster (Gearhead
  only relays it).
* The exact default sensor subscription set of the stock phone.
* VehicleEnergyForecast field 3 (forecast quality) values.

Answers with evidence (a log, a capture, a reference to code you analysed) are
welcome as issues or pull requests to these pages.
