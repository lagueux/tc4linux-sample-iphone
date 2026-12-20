UAT 000071 - iPhone AFC file system plugin (read-only), hardware-free fixture
=============================================================================

Contents
  fake-bin/idevice_id, fake-bin/ideviceinfo, fake-bin/afcclient
      POSIX sh mocks of the libimobiledevice-utils tools. They simulate two
      connected devices that are both named "iPhone" (shown as
      "iPhone (00008110)" and "iPhone (00008120)") with this tree:
        /Docs/No device found.txt   25 bytes  "payload: No device found"
        /Docs/[disconnected]        15 bytes  "[disconnected]"
        /Docs/notes.txt              6 bytes  "notes"
        /Docs/escape -> /etc        symlink (must stay hidden / refused)
        /Crash                      listing dies mid-way (simulated unplug)
        /Slow/big.bin               download hangs (use it to test Cancel)
  verify-iphone-bundle.py
      Stdlib Python check of a built iPhone.tc4lplugin bundle (layout, 0755,
      no symlinks, no .so, no stale CHECKSUMS*) plus an SDK 2 wire session:
      read-only handshake, NotSupported mutations, missing-tool guidance,
      and a fake-bin list/stat/read round trip.

Automated check
  ./verify-iphone-bundle.py [path/to/iPhone.tc4lplugin]
  (default: $OUT_DIR or ~/Developer/tc4/tc4linux-plugins-uat) -> RESULT: PASS

Manual UAT in tc4linux
  Start tc4linux with the mocks first on PATH, e.g.
    PATH="$PWD/fake-bin:$PATH" tc4linux
  Optional: TC4_FAKE_UDIDS="00008110-AAAA1111" shows only one device;
  TC4_FAKE_UDIDS="" simulates no device connected.
