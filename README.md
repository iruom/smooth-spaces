# smooth-spaces

**Makes the macOS trackpad swipe between desktops (Spaces) run at its normal speed on 120 Hz ProMotion displays.**

[日本語](README.ja.md)

On a 120 Hz display, switching desktops takes almost twice as long as on a 60 Hz one. smooth-spaces gives you the 60 Hz timing and spring back, drawn at the full 120 Hz. It does not remove the animation.

| Moving to the next desktop | Time |
| --- | --- |
| Dock at 60 Hz (calculated) | 533 ms |
| Dock at 120 Hz (calculated) | 992 ms |
| smooth-spaces at 120 Hz (measured) | 534 ms |

> **Beta.** It has been tried on one machine: a MacBook Pro with M3 Pro, its built-in display, and macOS 27.0.

## Why it is slow

After you lift your fingers, the Dock (macOS 27.0) runs this once per frame:

```
v = v * 0.695 + 2 * (target - x)
x = x + v * frame_duration
```

The spring and the friction advance per *frame*, but the movement advances per *second*. At 120 Hz each frame moves half as far while the friction is applied just as often, so the motion is slower and has a different shape.

## What it does

- While your fingers are down, it passes their movement straight to the Dock.
- When you let go, it works out the rest of the motion with the same formula at 60 steps per second, then plays it back in real time, filling in the frames between. The speed of your swipe carries over.
- The bounce at the first and last desktop, and grabbing the desktops while they are still moving, follow the Dock too.

It does not modify the Dock, inject code, or need System Integrity Protection to be turned off.

## Install

You need macOS 27 and the Xcode Command Line Tools (`xcode-select --install`).

```
make install
```

Then turn on **smooth-spaces** in System Settings > Privacy & Security > Accessibility. It starts working within a few seconds, and starts by itself when you log in.

- Do not open the program from Finder. That starts a second copy under Terminal, which asks for permission again.
- After you update smooth-spaces, macOS treats it as a new program. Remove the old entry from the Accessibility list and add it again.

To make it faster than 60 Hz, give a speed: `make install SPEED=1.5`.

## Uninstall

```
make uninstall
```

This stops it and lists the files to move to the Trash. The original animation returns immediately.

## Limits

- It affects trackpad swipes only. `Control` + arrow keys keep the original speed.
- External and multiple displays have not been tested.
- It relies on undocumented details of macOS, so a macOS update can break it.
- Do not run it together with other tools that handle the same swipe, such as iss.

## Privacy

Accessibility permission is needed to receive and send trackpad gestures. smooth-spaces listens only to gesture events, not to the keyboard. It never uses the network, and it records nothing unless you start it with `--log`.

## Tests

```
make test
```

This compares the motion with the Dock's formula, and simulates quick swipes in a row. It does not move your screen.

## Credits

Based on [iss](https://github.com/joshuarli/iss) by joshuarli, which removes the animation instead. The way swipes are sent to the Dock on macOS 27 was worked out there, and that code is used here. See [LICENSE](LICENSE).
