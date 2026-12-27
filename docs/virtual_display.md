# Virtual display

On a Mac, Sunshine streams a display at the size that display has. If the client's screen has another resolution, the
picture is scaled. VDisplay (`tools/virtual-display`) adds a virtual display, and its prep command sets that display to
the resolution and frame rate of each client that connects.

> [!WARNING]
> VDisplay uses `CGVirtualDisplay`, a private Apple API. Apple does not document or support it, and a macOS update may
> change or remove it.

## Setup

1. Build and install VDisplay as the user who runs Sunshine (macOS 14 or newer, Xcode command line tools):

   ```sh
   cd tools/virtual-display
   ./build.sh            # or SIGN_IDENTITY="<identity>" ./build.sh
   ./install.sh          # copies it to ~/Applications and starts it now and at every login
   ```

2. Make sure VDisplay is the main display. On a Mac without a monitor it is the only one. With a monitor attached,
   choose it in **System Settings > Displays** (VDisplay, **Use as: Main display**).
3. Leave [output_name](configuration.md#output_name) empty, so Sunshine streams the main display. Do not set it to
   VDisplay's id: macOS can assign a new id whenever the display is created again, and Sunshine then waits several
   seconds on every connection for a display that no longer exists.
4. Add the prep command to the application in `~/.config/sunshine/apps.json` and restart Sunshine:

   ```json
   {
     "name": "Desktop",
     "image-path": "desktop.png",
     "prep-cmd": [
       {
         "do": "$(HOME)/Applications/VDisplay.app/Contents/Resources/vdisplay-for-client.sh",
         "undo": ""
       }
     ],
     "prep-cmd-on-resume": true
   }
   ```

   Without `prep-cmd-on-resume`, the command runs only when the application is launched. A second device that
   connects to the application the first one left running would get the first device's resolution.
5. In Moonlight, select the resolution and frame rate of the client's screen.

## Behavior

- The command asks VDisplay for the client's mode and waits until the display has it, normally up to about 6 seconds.
  If the mode is already right, it changes nothing.
- VDisplay has to be running before a client connects; the LaunchAgent that `install.sh` adds starts it at login.
  Sunshine checks the display and encoder before it runs prep commands, so on a Mac without a monitor a connection can
  fail while VDisplay is off. If another display is attached, the command can start VDisplay itself.
- It never stops a stream from starting. If VDisplay is missing or refuses the mode, the stream starts on the current
  mode and Sunshine scales the picture.
- VDisplay accepts 320x320 to 3840x2160. Other sizes leave the display as it is.
- The mode is always set without HiDPI ("Retina"), because
  [HiDPI limits capture to 60 fps](macos_upgrade.md#headless-macs-and-virtual-displays-avoid-hidpi).
- The display keeps the last client's mode after the stream ends.
- If a second client joins while another one is streaming, the display does not change. A client that lost its
  connection without ending the stream counts as streaming until [ping_timeout](configuration.md#ping_timeout) has
  passed (10 seconds by default). A second device that resumes within that time keeps the first one's resolution;
  disconnect and connect again after it.

## Troubleshooting

`~/Library/Logs/sunshine/vdisplay-for-client.log` has one line per connection:

| Log line | Meaning |
|----------|---------|
| `display set to 2560x1440@120` | The display was changed. |
| `already 2560x1440@120` | Nothing to change. |
| `VDisplay is not installed` | Run `tools/virtual-display/install.sh` as the user who runs Sunshine. |
| `display is still 1920x1080@60 after 6 s` | The size or the frame rate did not change in time. See `~/Library/Logs/vdisplay.log`. |

If there is no new line when a second device connects, check that `prep-cmd-on-resume` is `true`. If the Sunshine log
says `Another session is still active, not running prep commands on resume`, the previous client was still counted as
streaming: wait for `ping_timeout` and connect again.

To remove VDisplay, run `tools/virtual-display/uninstall.sh` and delete the prep command from the application.
