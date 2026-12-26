# renku-usbdac

한국어 버전은 [`README.ko.md`](README.ko.md) 참고 / For Korean, see
[`README.ko.md`](README.ko.md).

A userspace tool for [RenkuOS](https://github.com/RenkuOS/Source) (a
Haiku-based system) that keeps the **default audio output** pointed at
a USB DAC whenever one is plugged in, and falls back to the internal
speaker when the DAC is unplugged.

## Why this is not a kernel driver

Haiku already ships `usb_audio`, an in-tree kernel driver that
publishes a USB Audio Class device as `/dev/audio/hmulti/usb` and, via
the `multi_audio` media add-on, as a live media node. What is still
missing:

- `media_server` does not automatically re-target its default output
  when a DAC is plugged in.
- On boot, the mixer-to-DAC connection format sometimes disagrees with
  the DAC's own clock, which produces grossly distorted "zipping"
  playback.
- When the DAC is unplugged there is no fallback to the internal codec.

`renku-usbdac` fixes those three with the Media Kit (`BMediaRoster`).
It is a plain C++ CLI, built with `g++`, not a kernel module.

## Build and install

```
./install.sh
```

Installs:

| Path | What |
|---|---|
| `~/config/non-packaged/bin/renku-usbdac` | CLI binary |
| `~/config/settings/launch/renku-usbdac` | `launch_daemon` job that starts `watch` at login |
| `~/config/var/log/renku-usbdac-watch.log` | log for the watch daemon |

`install.sh` also starts the watch daemon in the current session.

## Usage

```
renku-usbdac list              list physical audio output nodes
renku-usbdac status            show the current default audio output
renku-usbdac set-usb           switch default to USB DAC + re-negotiate rate
renku-usbdac set <id>          switch default to a specific node id
renku-usbdac watch             poll and switch on DAC (dis)appear
renku-usbdac params [id]       dump a node's whole BParameterWeb
renku-usbdac rates [id]        list the sample rates a node supports
renku-usbdac rate <hz> [id]    set the DAC's sample rate
```

Example (DAC already plugged in):

```
$ renku-usbdac list
physical audio outputs (2):
  *    id=2     Intel SOF Speaker
    U  id=6     V6633?
$ renku-usbdac set-usb
default audio output switched to node id=6
DAC 출력 주파수: re-asserted to 384000 Hz (forces graph re-negotiation)
```

## How it works

### Routing
1. Call `BMediaRoster::GetLiveNodes` with
   `B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT` to get all live physical
   soundcard outputs.
2. If there is a `usb*` entry under `/dev/audio/hmulti/`, treat it as
   "a USB DAC is present". The `multi_audio` add-on names nodes after
   the USB product string ("V6633" etc.), which varies per device, so
   we combine the `/dev` signal with a node-name exclusion rule: a
   node whose name does **not** start with a known internal-codec
   prefix (SOF, HDA, Realtek, …) is the USB DAC.
3. `BMediaRoster::SetAudioOutput(node)` points the mixer at that node
   as its default output. Streams opened after this point flow to the
   USB DAC.

Apps that are already playing usually will not notice the switch;
reopen the track or restart the player.

### Hot-plug / hot-unplug
`watch` polls every 2 s:

- DAC appears → `SetAudioOutput(USB DAC)` + rate re-assert.
- DAC disappears → find an internal-codec node and
  `SetAudioOutput(internal)` + rate re-assert.

A `launch_daemon` job launches `watch` at login so the user never has
to think about it.

### Why the "zipping" distortion appeared and then went away
Haiku's `usb_audio` initialises the DAC at (for example)
384 kHz / 32-bit on boot, but the mixer-to-DAC connection format in
`media_server` sometimes ends up disagreeing with that clock. The
syslog line

    _MultiSetGlobalFormat::Rate mismatch on shared clock 1 ...
                                                   not reconciled

is the symptom: the DAC keeps consuming samples at its own clock, but
the samples it gets are not in the format it expects, so the output
turns into high-pitched garbage.

Writing the DAC's "output frequency" parameter with
`BParameter::SetValue()` — even to its own current value — causes
`media_server` to re-negotiate the mixer-to-DAC connection, which
clears the mismatch and restores clean audio. `set-usb` and `watch`
both do this automatically right after switching.

### Why we cannot "set the mixer to 384 kHz"
The Haiku system audio mixer does **not** expose a sample-rate
parameter through its BParameterWeb. The mixer's output format tracks
whatever physical output it is connected to. So:

1. `usb_audio` runs the DAC at 384 kHz by default.
2. `set-usb` re-negotiates the mixer-to-DAC connection.
3. The mixer then outputs 384 kHz / 32-bit automatically.
4. An app feeding the mixer at, say, 48 kHz float is upsampled inside
   the mixer to 384 kHz (algorithm: the "리샘플링 알고리즘"
   parameter, default: high-quality linear interpolation) and sent to
   the DAC.

In other words the DAC's rate *is* the final output rate; the user
does not set the mixer rate separately. Running the mixer natively at
384 kHz would require patching the Haiku media-mixer core, which is
out of scope here.

## Limitations

- A truly bit-perfect path is not available: the Haiku mixer always
  resamples. Avoiding that requires changes to the `mixer` add-on,
  not to this tool.
- Native DSD / DoP are refused by `usb_audio`
  (`formats 0x80000000 are not supported`). That is a kernel-driver
  patch, also out of scope here.
- Seamless unplug on the Dell Chromebook 3110 depends on patch
  [`0008-sof-release-the-DAI-on-PCM_FREE`](https://github.com/rainygirl/renkuos-chromebook-3110-patch/blob/main/patches/0008-sof-release-the-DAI-on-PCM_FREE-so-the-speaker-works.patch)
  in `renkuos-chromebook-3110-patch`. Without it, the SOF driver only
  sends `PCM_FREE` on close and leaves the SSP1 DAI bound to the
  freed stream, so the next `STREAM_TRIG_START` returns `-16` (EBUSY)
  followed by a permanent `-22` (EINVAL) — the internal speaker
  never comes back after the mixer has reconnected it once. The
  patch pairs `PCM_FREE` with `DAI_CONFIG(HW_FREE)` the way Linux
  does and fixes it at the kernel level. If audio from the internal
  speaker stops working after a USB DAC plug / unplug cycle and the
  patch is not yet installed, a reboot is the workaround.

## Layout

```
renku-usbdac/
├── README.md               English (primary)
├── README.ko.md            Korean
├── Makefile                top-level build
├── install.sh              one-shot build/install/activate
├── launch/
│   └── renku-usbdac        launch_daemon job config
└── userspace/
    ├── renku_usbdac.cpp    Media Kit glue
    └── Makefile
```

## AI disclosure

Parts of this tool were developed with the assistance of AI coding
tools (Anthropic's Claude).

## License

MIT
