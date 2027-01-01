# Trackpad gesture tests

These cover forwarding of macOS trackpad gestures from the settings page down to
the calls into moonlight-common-c. They build on macOS only and need the Qt SDK,
the submodules and the prebuilt libraries from `setup-deps.py`, like Moonlight
itself. Moonlight doesn't have to be built first.

```
mkdir -p build/tests && cd build/tests
qmake6 ../../tests/macgestures/macgestures.pro
make && make check
```

To run a single test, start its binary directly, for example
`send/tst_macgesture_send restOfFailedGestureStaysLocal`.

| Test | Covers |
| --- | --- |
| `send` | What is sent, the packet layout, failed sends and cancels (`macgesture_send.h`) |
| `tap` | Permission, focus checks, which events the local Mac still gets, teardown (`macgesture_tap.mm`) |
| `input` | When `SdlInputHandler` starts and stops the event tap |
| `settings` | Off by default, saved, and the checkbox in `SettingsView.qml` |
| `input-legacy`, `settings-legacy` | The same code built without the gesture extension |

moonlight-common-c is always replaced by a recorder (`fakehost.h`), so the results
don't depend on whether the submodule already has the extension. If it does, its
declarations are used and have to match. To build against another checkout, add
`COMMON_C_SRC=/path/to/moonlight-common-c/src` to the `qmake6` command.

The tests don't create an event tap, post events, open a window or a connection,
use input devices, or touch the settings of an installed Moonlight. They don't need
Accessibility permission either.

## Not covered

These need two Macs and a trackpad:

* whether the system delivers each gesture with the fields and phases used here.
  They are undocumented and may change between macOS versions
* the Accessibility prompt and a real event tap, including timeouts
* the real input queue and the host. Moonlight relies on moonlight-common-c to
  accept a cancel even when that queue is full
