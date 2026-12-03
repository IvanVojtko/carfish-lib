# AAP framing

The Android Auto Protocol is a stream of frames multiplexing numbered channels.
The byte stream is **identical over USB and TCP**; only how frames map onto USB
transfers matters (below). Implementation: `include/carfish/framer.h`,
`src/aap/framer.cpp`, tests in `tests/test_framer.cpp`.

## Frame layout

All integers big-endian.

```
+---------+---------+---------------+---------------------------+-------------+
| channel | flags   | frame_len u16 | total_len u32 (see below) | payload     |
+---------+---------+---------------+---------------------------+-------------+
flags: 0x01 FIRST   0x02 LAST   0x04 CONTROL   0x08 ENCRYPTED
```

* `channel` — 0 is the control channel; every other channel number equals the
  service id the head unit assigned in service discovery.
* `frame_len` — size of this frame's payload **as it is on the wire**, i.e. the
  ciphertext size when encrypted.
* `total_len` — present only on the first frame of a fragmented message
  (FIRST set, LAST not set). It is the **plaintext** size of the whole message.
* `CONTROL` — set only on CHANNEL_OPEN_REQUEST / RESPONSE (and channel close),
  which travel **on the service's own channel**. Ordinary messages on channel 0
  do not set it.
* `ENCRYPTED` — set on every frame after AUTH_COMPLETE.

A message payload (the reassembled plaintext) is `u16 message_id` followed by
the body. Bodies are protobuf (proto2, lite), except the version messages
(raw shorts) and media DATA (`u64 timestamp_us` + raw bytes).

## Fragmentation

* The largest frame the stock phone sends is **16128 bytes including the
  header**. Some head units (Hyundai / Kia, Mobis) size their receive buffer to
  exactly that, so never exceed it.
* Middle fragments have neither FIRST nor LAST (flags `0x00` plus
  ENCRYPTED/CONTROL as applicable).
* Fragments of different channels may interleave; reassembly is per channel.
* **Control-channel messages are never fragmented** by a real phone. A Skoda
  head unit (protocol 1.4) silently ignored a 17 KB service discovery request
  split into two fragments. Keep channel-0 messages below one frame (the
  session shrinks the icons in that request until it fits).

## Encryption is per fragment

After the TLS handshake each fragment's plaintext is encrypted **on its own**
(one or more TLS records), and those records are that frame's payload. The
receiver decrypts each frame independently, then reassembles. Consequently a
frame grows by the TLS overhead: with AES-GCM (what head units negotiate)
5 bytes record header + 8 bytes explicit nonce + 16 bytes tag = 29 bytes. The
library therefore cuts plaintext chunks at `16128 − 8 − 29` bytes so an
encrypted first fragment still fits (it came out at 16157 bytes before, which a
Mobis unit rejected).

## USB transfer rules

Learned from Mobis head units (Hyundai i30N, protocol 1.0) and matching
[F-Auto PR #342](https://github.com/malashhab/F-Auto) "mobis-usb-framing":

1. **One frame per USB bulk transfer.** These head units parse exactly one AAP
   frame per transfer and reset USB when a frame is split across transfers or
   two frames share one. The session hands the transport one frame per
   `write()`, and `UsbFfsTransport` writes each as one transfer. (Writing whole
   messages in 16 KiB chunks made the car drop the session after 1–3 minutes.)
2. **No transfer length that is a multiple of 512** (the high-speed bulk max
   packet size): such a transfer has no short packet to end it, so the host's
   read runs into the next frame. The framer moves one byte into the next
   fragment when a frame would land on a multiple; for control messages, which
   must stay whole, the USB writer sends a zero-length packet after the frame.

Over TCP these rules are harmless.

## Errors

On a framing error the stock phone sends message id `0xFFFF` on channel 0 and
drops the link. Head units report problems with id `0x00FF` ("unexpected
message"). A decryption failure is fatal for the session; its reason names the
channel, the frame size, the kind of TLS record (its header travels in clear:
an alert means the head unit is ending TLS itself) and OpenSSL's error, e.g.
`can't decrypt a message from the head unit (channel 3, 37 B, TLS application
data 1703030020…): … bad record mac`.
