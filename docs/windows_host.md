# Windows host

This fork also builds for Windows 10 and 11. Everything that upstream Sunshine does on Windows works the same way. This
page covers what the fork adds, what the installer changes on the PC, and how to remove all of it again.

## Features

| Feature | Windows host |
|---------|--------------|
| [Clipboard sharing](clipboard.md#windows-hosts) | Text, PNG, HTML and RTF in both directions. Refused while the session is locked, a User Account Control prompt is shown, or nobody is logged on. |
| [Trackpad gestures](trackpad.md#windows-hosts) | Scrolling with momentum, pinch to zoom, and swipes for virtual desktops, Task View, Start and the desktop. No rotate and no smart zoom. |
| [Microphone passthrough](microphone.md#windows-hosts) | Only into a virtual audio cable that you have installed yourself and named in `mic_device`. |
| Resolution of the client | Part of upstream Sunshine, off by default. See [Resolution](#resolution). |
| Virtual display | Not included. See [Resolution](#resolution). |

The clipboard and the trackpad use only documented Windows functions of the host's own process: a clipboard listener
and `SendInput`. The fork adds no driver, installs no system-wide hook, and loads no code into other programs.
Upstream Sunshine changes one Windows graphics function inside its own process (with MinHook) so that screen capture
works on PCs with two GPUs. That does not reach other programs either.

## Install

Download the installer that the **Farshine Windows** workflow attaches to its run, and see
[Getting started](getting_started.md#installer-recommended) for the SmartScreen warning about an unknown publisher.

> [!WARNING]
> The installer uses the same product identity, folder and service name as upstream Sunshine. If upstream Sunshine is
> installed, this installer replaces it and keeps its configuration and paired clients. The upstream installer replaces
> this fork in the same way.

The installer copies the files to `C:\Program Files\Sunshine`, adds that folder and its `tools` folder to the system's
`PATH`, and can add inbound firewall rules for `sunshine.exe` and the `SunshineService` service that starts with
Windows.

## Drivers

The installer contains no driver and installs none. Three drivers can come into play later, and all of them can be left
out:

| Driver | When it is installed | How to leave it out |
|--------|----------------------|---------------------|
| Steam Streaming Speakers (Valve) | By Sunshine, when it starts to capture audio and Steam is installed but the device is missing | `install_steam_audio_drivers = disabled` |
| Virtual HID Broker (LizardByte, paid) | Only by you, as a separate download, for virtual gamepads and a virtual keyboard and mouse | Do not install it. `gamepad_driver = none` also stops the reminders. |
| ViGEmBus (end of life) | Only by you, as a separate download, for virtual gamepads | Do not install it. `gamepad_driver = none` also stops the reminders. |

Without the last two, the keyboard and the mouse use `SendInput` and gamepads of the client do not work.

> [!NOTE]
> Some games with anti-cheat software ignore or reject input that does not come from a physical device, whether it is
> sent with `SendInput` or by a virtual device. That applies to every streaming host, and this fork does nothing to get
> around it.

## Resolution

Sunshine can switch the display to the resolution and frame rate of the client and restore it afterwards. Set
[dd_configuration_option](configuration.md#dd_configuration_option) to `verify_only` or one of the stronger choices;
[dd_resolution_option](configuration.md#dd_resolution_option) and
[dd_refresh_rate_option](configuration.md#dd_refresh_rate_option) then follow the client by default. Moonlight's
*Optimize game settings* has to be on for the resolution. [dd_mode_remapping](configuration.md#dd_mode_remapping) maps
a request to another mode.

Windows can only switch to modes that the display offers. For a size that your monitor does not have, or for a PC
without a monitor, you need a dummy plug or a virtual display. Windows has no virtual display of its own, and a
program that adds one needs a display driver. This fork does not include one. If you have installed a virtual display,
choose it with [output_name](configuration.md#output_name); `dd_configuration_option = ensure_only_display` turns the
other displays off while you stream.

## Remove

1. Uninstall **Sunshine** in **Settings > Apps > Installed apps**. This removes the program, the service, the firewall
   rules and the `PATH` entries, and restores changed NVIDIA driver settings.
2. Your settings stay. To remove them too, delete these as administrator:
   - `C:\Program Files\Sunshine` (configuration, paired clients, credentials and covers)
   - `C:\Windows\Temp\sunshine.log` and older logs next to it
   - `%LOCALAPPDATA%\LizardByte\Sunshine` and `%TEMP%\Sunshine` (start type of the service, and installer logs)
3. If you let Sunshine install Steam Streaming Speakers and do not want them, uninstall the device in **Device Manager >
   Sound, video and game controllers**. Steam uses the same device for Remote Play.
