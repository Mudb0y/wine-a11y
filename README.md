# wine-a11y — a speech bridge for Wine on NixOS

wine-a11y makes Windows programs running under Wine talk to your Linux
screen reader. It runs one small helper process inside every Wine prefix
and does two jobs at once:

1. It serves the NVDA controller endpoint. Self-voicing Windows apps and
   audio games ship their own unmodified `nvdaControllerClient.dll` and
   try to talk to NVDA over local RPC. wine-a11y registers the exact same
   endpoint a real NVDA would, so those apps connect to it thinking NVDA
   is running, and everything they say comes out of your Linux speech
   stack.
2. It screen-reads generic Windows GUIs. WinEvent hooks watch every
   process in the prefix for focus and typing, identify the focused
   control by its Win32 class, and speak it. This covers standard
   controls (buttons, edit fields, lists, menus, dialogs); it is a
   focus-and-typing reader, not a full review-mode screen reader.

Both paths speak through the winelib bridges from
[prism](https://github.com/ethindp/prism): via Orca's D-Bus remote
controller when Orca (version 49 or newer) is running, and directly
through speech-dispatcher otherwise. One 64-bit instance serves 32-bit
and 64-bit programs alike, because the RPC crosses the process boundary.

This project is NixOS-specific. The autostart mechanism relies on the
stable `/run/current-system` path that only NixOS provides, and the
packages are built with Nix. The core C code would port to other distros,
but the plumbing here would not.

## What is in this repository

`pkgs/wine-a11y/` contains the bridge itself: plain C built with winegcc
into a winelib executable. `bridge.c` is the speech layer and the NVDA
RPC server, `reader.c` is the screen reader, `main.c` ties them into one
process, and `testclient.c` is a diagnostic client that drives the NVDA
endpoint the way a game would.

`pkgs/prism-winelibs.nix` packages prism's Wine bridge libraries, which
wine-a11y loads at runtime to reach Orca and speech-dispatcher.

`patches/` holds two patches applied to Wine so the bridge starts
automatically. The first registers wine-a11y as an auto-start Wine
service in `wine.inf`, which means `services.exe` starts it on every
prefix boot, including a plain `wine game.exe` on an existing prefix.
The second makes `wineboot` launch it even earlier, before the
prefix-initialization dialogs, so the "please wait" window and the
Wine Mono and Gecko install prompts speak on a brand-new prefix.

`flake.nix` exposes an overlay, a NixOS module, and the individual
packages.

## Requirements

You need NixOS with flakes enabled, on x86_64-linux. For speech output
you need either Orca 49 or newer running (wine-a11y reaches it over the
D-Bus remote controller) or a working speech-dispatcher setup, which
Orca users have anyway. Nothing needs to be installed inside the Wine
prefixes themselves, and prefixes need no per-prefix setup at all.

## Setup

Add this repository as an input to your system flake and import the
module. In your `flake.nix`:

```nix
inputs.wine-a11y = {
  url = "github:YOURNAME/wine-a11y"; # or a local path while testing
  inputs.nixpkgs.follows = "nixpkgs";
};
```

Then add `inputs.wine-a11y.nixosModules.default` to the `modules` list of
your `nixosSystem` call.

The module does two things: it applies the overlay, which replaces
`wineWow64Packages.full` with the patched Wine, and it installs the
wine-a11y package system-wide. The second part is required, not
cosmetic: the patched Wine starts the fixed path
`/run/current-system/sw/bin/wine-a11y-launcher`, and that path only
exists because the package is in `environment.systemPackages`. If the
launcher is missing, Wine still works normally; the service just fails
quietly and apps get no speech.

Finally, make sure the Wine you actually use is `wineWow64Packages.full`
(for example `environment.systemPackages = [ pkgs.wineWow64Packages.full ]`),
because that is the attribute the overlay patches.

Be aware of the build cost: patching `wine.inf` means Wine rebuilds from
source, which takes roughly an hour on a decent machine. It is a leaf
package, so nothing else rebuilds because of it, and later rebuilds hit
the same store path until you bump nixpkgs.

## Trying it out

After a rebuild and switch, boot any prefix, for example with
`wineboot -u`. Within a few seconds of the prefix coming up, the bridge
should be running. Two ways to verify:

- Run `wine wine-a11y-test.exe.so`. This connects to the NVDA endpoint
  exactly like a self-voicing game would and speaks a test message. If
  you hear it through Orca or speech-dispatcher, the whole chain works.
- Start any Windows program with a normal GUI, for example
  `wine notepad`, and tab around. Focused controls and typed characters
  should be spoken.

You can also run the bridge by hand in the foreground with
`wine wine-a11y.exe.so`, which prints diagnostics to the terminal; a
singleton mutex makes a second instance exit immediately, so this never
conflicts with the autostarted service.

## Using it without patching Wine

If you would rather not carry a from-source Wine build, skip the module,
apply only the overlay (or just build the packages), and start the
bridge yourself inside a prefix with `wine wine-a11y.exe.so &` before
launching your program. Everything works the same; you just lose the
automatic start and the spoken prefix-initialization dialogs.

## Limitations

The screen reader identifies controls by their Win32 class and speaks
focus and typing. Apps drawing their own UI without standard controls,
or exposing themselves only via IAccessible or UI Automation, are not
read yet. There is no SAPI 5 speech engine either, so Windows apps that
speak via SAPI rather than the NVDA controller API remain silent for
now. The NVDA endpoint implements the controller API's speech and
braille-message calls that shipped clients actually use, not every
function NVDA exports.

## Licensing

The NVDA controller interface definitions come from the NVDA project and
are LGPL 2.1; the wine-a11y package is marked accordingly. Prism is
MPL 2.0. The Wine patches apply to Wine, which is LGPL 2.1 or later.
