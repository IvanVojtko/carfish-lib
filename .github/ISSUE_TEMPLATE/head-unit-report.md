---
name: Head-unit report
about: Report how a car / head unit behaves (working or not)
title: "[head unit] <make> <model> <year> — <USB|wireless>"
labels: head-unit
---

**Car and head unit**
- Make / model / year:
- Head unit (if known, e.g. "SYNC 4", "MIB3", aftermarket model):
- Protocol: Android Auto / MirrorLink
- Connection: USB / wireless / wireless dongle (which):

**Phone side**
- Application and version (e.g. Carfish 0.4.0):
- Phone and OS version:

**What happens**
- [ ] Projection starts
- [ ] Touch works
- [ ] Media audio
- [ ] Steering-wheel buttons
- [ ] Microphone / voice button
- [ ] Turn-by-turn in the instrument cluster
- [ ] Call screen in Android Auto
- [ ] Now playing on the car's own screens

Describe what goes wrong, if anything:

**Log** (scrubbed: no GPS positions, MAC addresses, WiFi names, phone numbers)

```
Head unit protocol …
head unit services: …
head unit sensors: …
video config …
…
session failed: … last messages: …
```

For MirrorLink: the lines from `MirrorLink server on …` on (`the car is: …`,
`the car's display`, `the car's controls`, the profile in use), and the
helper's `usb:` / `dhcp:` lines.
