# M4 Board addon for Retro Virtual Machine 2.x

This addon emulates the M4 Board, Duke's WiFi/microSD expansion for the Amstrad CPC. It works on the **CPC 464, 664 and 6128** in RVM 2.x, on **Windows, Linux and the Raspberry Pi** (64-bit). Plus models and the GX4000 are not supported.

It works together with the [1MB RAM expansion addon](https://github.com/vaspervnp/RVM_1MB_ADDON) and the [SYMBiFACE II addon](https://github.com/vaspervnp/RVM_SYMBiFACEII_ADDON) on the same machine.

## How it works

RVM 2.x has no official plugin API. It is built on LuaJIT, though, and loads each device listed in a machine file with `require(class)`. That lookup searches LuaJIT's standard module folders:
- **Windows:** the `lua\` folder next to `RetroVirtualMachine.exe`.
- **Linux:** `/usr/local/share/lua/5.1/`, and also `./` (RVM's working folder).

The addon has these parts:

| File | Role |
|---|---|
| `lua/rvm/machine/amstradcpc/devices/misc/m4.lua` | The RVM device. It loads the native library and attaches it to the machine. |
| `.../misc/m4/m4rvm.dll` (Windows) or `m4rvm.so` (Linux) | Native emulation, built from `src/m4rvm.c`. It chains RVM's own C hooks the same way RVM's built-in devices do. |
| `.../misc/m4/M4ROM.ROM` | The M4 ROM (v2.0.6). |

**The M4 ROM is not in this repository, but the release packages include it.** To build them, get `M4ROM.ROM` from Duke's M4 Board firmware download and pass its path to the build scripts. Packages built without it ask for it when they install; an update then keeps the one already installed.

`src/m4rvm.c` keeps everything platform-specific in one "host" section: files and folders, the PC's IP address, and HTTP downloads. Windows uses Win32 and WinINet. Linux uses POSIX calls and libcurl, which is loaded only when `|HTTPGET` runs, so a PC without libcurl just can't download.

The DLL hooks three things:
- **Z80 `OUT`.** Writes to `&FExx` are buffered as the command packet, and a write to `&FCxx` executes it.
- **The memory mapper.** When the M4's ROM slot is selected and the upper ROM is enabled, `&C000-&FFFF` maps to a writable copy of the M4 ROM. The board writes its replies into that copy: responses at `&E800` and config at `&F400`, as on the real board.
- **Reset.** A power-on reset reloads the ROM image and closes open files.

The SD card is a folder on your PC, and WiFi uses the PC's internet connection. Long file names work. `|DIR` and `CAT` show 8.3 names, and `|LS` shows long names.

## Install on Linux and Raspberry Pi

Close RVM, unpack `m4board-rvm-linux-1.2.0.tar.gz`, and run the installer from its folder:

```
tar xzf m4board-rvm-linux-1.2.0.tar.gz
cd m4board-rvm-linux-1.2.0
./install.sh
```

**Raspberry Pi:** use `m4board-rvm-linux-arm64-1.2.0.tar.gz` instead, with the Linux arm64 version of RVM and a 64-bit Raspberry Pi OS. RVM for the Pi comes as a zip: unpack it in your home folder and make it executable (`chmod +x RetroVirtualMachine`) so that the installer finds it. The Pi package was tested with RVM 2.1.20 arm64 in an ARM emulator (QEMU), not yet on a real Pi.

The installer:
- **Finds RVM.** It looks for a running RVM, then `RetroVirtualMachine` on the `PATH`, then desktop entries (the `.deb` package installs one), then `/opt` and `~/.local/bin`, then an AppImage or unpacked build in your home folder. It stops if it finds none (`--force` installs anyway).
- **Installs the M4 ROM** from the package. `--rom /path/to/M4ROM.ROM` installs another one.
- **Installs the addon** into `/usr/local/share/lua/5.1`, which Linux RVM searches. It asks for your `sudo` password for that.
- **Adds a machine.** It creates `~/M4 Board/Amstrad CPC 6128 M4.rvm` with an SD card folder `~/M4 Board/sd` and adds it to RVM's machine list (`~/.config/Retro Virtual Machine v2.x/machines.lson`). As on Windows, this is what makes **Expansions → M4 Board** show in the menu. It's skipped if RVM already lists a machine with an M4, and `--no-machine` skips it.

Options: `--machine-dir <folder>` puts the machine elsewhere, and `--lua-dir <folder>` installs the addon elsewhere (it must be a folder RVM's LuaJIT searches).

**Uninstalling:**

```
/usr/local/share/lua/5.1/rvm/machine/amstradcpc/devices/misc/m4/install.sh --uninstall
```

It does what the Windows uninstaller does. It removes the machine it created (the SD folder is kept), turns every other M4 machine back into a stock CPC (keeping a `.m4bak` copy), and deletes the addon files.

On Linux the default SD card folder, when a machine doesn't set one, is `~/M4 Board/sd`. The addon's own folder is a system folder, so it can't hold the card. `|HTTPGET` needs libcurl (`libcurl4`, installed on almost every desktop Linux).

**Building it:** `linux/build-linux.sh /path/to/M4ROM.ROM` (needs gcc). It builds `m4rvm.so` and writes `dist/m4board-rvm-linux-<version>.tar.gz` with the ROM in it. Without the ROM argument, the package asks for the ROM when it installs. On a Raspberry Pi the same command builds the arm64 package. To build that one on a PC, use [Zig](https://ziglang.org) as a cross-compiler: `CC="zig cc -target aarch64-linux-gnu.2.28 -s" linux/build-linux.sh /path/to/M4ROM.ROM`.

**Running Linux RVM under WSL (Windows Subsystem for Linux).** RVM 2.1.20 for Linux crashes on startup when `DESKTOP_SESSION` isn't set, as in WSL. At startup it runs `strlen(getenv("DESKTOP_SESSION"))` without checking for NULL. Starting it with `DESKTOP_SESSION=ubuntu RetroVirtualMachine` gets past that. Under WSLg it then fails to create its OpenGL window (an X error from GLX). On a virtual X display it does run, with software OpenGL:

```
Xvfb :77 -screen 0 1600x1000x24 &
DISPLAY=:77 DESKTOP_SESSION=ubuntu WAYLAND_DISPLAY= LIBGL_ALWAYS_SOFTWARE=1 RetroVirtualMachine
```

That's how the Linux addon was tested. The M4 banner, `|DIR`, `RUN"` from the SD card, `|HTTPGET` and the options panel all work. Both crashes are RVM problems, not the addon's, and neither applies on a normal Linux desktop.

## Install on Windows

**With the setup.** Close RVM and run `M4Board-RVM-Setup-1.2.0.exe`. It finds RVM by itself and checks these places in order:
1. A running RVM.
2. Shortcuts on the desktop and in the Start menu.
3. The folders in RVM's own settings (its machine list and last-used folder).
4. Program Files, Downloads, Desktop and Documents.
5. If none of those turn it up, every local drive, two folders deep.

The folder page shows the copy it found and lists any others. **Browse** picks a different one, and setup won't continue unless the folder has `RetroVirtualMachine.exe`.

The task "Add an Amstrad CPC 6128 with an M4 Board" is checked by default:
- It creates `M4 Board\Amstrad CPC 6128 M4.rvm` (with an `sd` folder) next to RVM and adds it to RVM's machine list. That makes **Expansions → M4 Board** show in the menu.
- It is skipped if RVM already lists a machine with an M4.

Setup asks you to close RVM first, because RVM rewrites its machine list when it exits.

**Uninstalling.** Use Windows' "Installed apps" (the entry is "M4 Board for Retro Virtual Machine"). Uninstall:
- Removes the machine that setup created. Its `sd` folder is kept.
- Takes the M4 out of every other machine and gives it its stock class back, so RVM can still open it. A copy of each changed machine is kept as `<name>.rvm.m4bak`.

**Scripted installs:** `/VERYSILENT /CURRENTUSER /DIR="<RVM folder>"`. `/TASKS=""` skips the machine. `/NORVMCHECK` skips the "close RVM" check.

**Building the setup:** `setup\build-setup.ps1 -Rom <path to M4ROM.ROM>` builds the DLL and runs Inno Setup (6 or 7). The result goes to `setup\Output\`, with the ROM packed in. Without `-Rom`, the setup gets a page that asks for `M4ROM.ROM` (or `/ROM="<path>"` in a silent install).

**Without the setup.** Run `build.ps1`. It builds the DLL with MSVC and copies the files above into `G:\Amstrad\lua\...`. The parameters are `-RvmDir` and `-Rom`; `-NoInstall` only builds the DLL.

## Add it to a machine

In a CPC 464, 664 or 6128, open the devices panel and choose **Expansions → M4 Board**.

RVM has no plugin loading, so the addon gets into that menu this way:
- **Startup.** At startup RVM runs `require(class)` for every machine in its list. A machine that has an M4 attached is saved with a wrapper class, for example `rvm.machine.amstradcpc.m4.cpc6128` instead of `rvm.machine.amstradcpc.cpc6128`.
- **The wrapper.** Each wrapper module (`lua\rvm\machine\amstradcpc\m4\*.lua`) loads the M4 addon, which adds the Expansions entry, and then returns RVM's stock class. In memory the machine is an ordinary 6128, so SNA and state loading are unaffected.
- **Bootstrap.** The M4 appears in the menu only while at least one machine with an M4 is in RVM's list. `G:\Amstrad\M4\CPC6128_M4.rvm` is set up that way. If you remove every M4 machine, add the device by hand once (see below).
- **Removing it.** Taking the M4 out of a machine saves that machine with its stock class again.
- **Uninstalling.** A machine saved with a wrapper class won't load without the addon. The uninstaller fixes this for every machine in RVM's list. If you removed the addon by hand, take the M4 out of your machines first.

You can also add the M4 by editing the machine's `.rvm` file while RVM is closed. Example:

```
  devices : {
    {
      class : 'rvm.machine.amstradcpc.devices.misc.m4',
      sd : 'G:\\Amstrad\\M4\\sd',
      romSlot : 6,
      log : 'G:\\Amstrad\\M4\\m4.log'
    }
  },
```

All the options are optional:
- `sd` is the SD card folder. The default is `m4\sd` next to `m4.lua`, and the folder is created if it is missing.
- `rom` is the path to the ROM file. The default is `m4\M4ROM.ROM`.
- `romSlot` is the upper ROM number. The default is 6, the same as the real board.
- `log` writes a trace of every M4 command to a file, which helps with debugging.
- `wifi` turns the network on or off. The default is on.
- `netName`, `ssid` and `pw` are the board's network name, SSID and password.

## Options panel

A machine with an M4 gets an SD card icon on the right of the emulator toolbar, next to the disk drive icon. Its tooltip is "M4 Board". Click it to open the options; the emulator screen shrinks to the right while the panel is open, as with X-Mem. Click the icon again to close the panel.

- **SD card folder.** Click **Change folder...** and pick a folder. The board switches to it at once: open files are closed and the current directory goes back to the root.
- **WiFi.** The switch turns the network on or off. Fill in **Name**, **SSID** and **Password**, then click **Apply**.

The settings are saved with the machine. Running `|NETSET,"name=..., ssid=..., pw=..."` on the CPC changes them too, and the panel shows the new values.

**What WiFi does.** There is no real WiFi to join. With WiFi on, the board uses this PC's internet connection:
- `|NETSTAT` reports "connected", with the PC's IP address.
- `|HTTPGET,"host/path"` downloads into the current SD folder. `|HTTPGET,"host/path>name"` picks the file name, and a leading `@` hides the message. `http://` and `https://` prefixes also work.

The SSID and password are only stored and reported back, as on the real board. With WiFi off, `|NETSTAT` reports it is off and `|HTTPGET` refuses to download.

**If the toolbar icons on the right don't respond:** move the emulator window so it lines up with RVM's main window. RVM loses mouse clicks on the right end of that toolbar when the two windows are offset. This also affects its own disk drive and X-Mem icons.

When RVM saves a session, the addon stores the board's state in the device entry: the `state` field holds the board RAM (the M4's config at `&F400`) and `cwd` holds the current SD directory. A resumed session keeps working without a reset. A machine saved before the addon was installed needs one power cycle.

**Typing `|` in RVM:** RVM maps keys by their position on the keyboard. On the CPC, `|` is Shift+@, and @ sits where `[` is on a PC keyboard, so press **Shift+[**.

`G:\Amstrad\M4\CPC6128_M4.rvm` is a ready-made 6128 with the M4 attached.

## What works

**Files:** `OPEN`, `READ`, `READ2`, `WRITE`, `WRITE2`, `CLOSE`, `SEEK`, `EOF`, `FTELL` and `FSIZE`. Both AMSDOS mode (fd 1 = in, fd 2 = out) and real mode (fd 3 to 12) are supported. `LOAD"NAME"` also finds `NAME.BAS` and `NAME.BIN`.

**Directories:** `|DIR`, `CAT`, `|LS`, `|UDIR`, `|CD`, `|GETPATH`, `|MKDIR`, `|ERA`, `|REN`, `|FCP` (copy) and `FSTAT`. Paths cannot leave the SD folder.

**System:** `C_CONFIG`, `C_ROMWRITE`, `|TIME` (PC clock), `|VERSION` and free space.

**Network:** `|NETSTAT`, `|NETSET`, `|HTTPGET` and C_GETNETWORK, through the PC's internet connection (see Options panel).

**`|HTTPMEM`:** `|HTTPMEM,"example.com",&4000,2000` downloads up to 2000 bytes into CPC memory at &4000. The PC fetches the page (C_HTTPGETMEM) and the ROM copies it in chunks with C_COPYBUF.

**Sockets:** the M4 network API (C_NETSOCKET, C_NETCONNECT, C_NETSEND, C_NETRECV, C_NETCLOSE, C_NETHOSTIP, C_NETBIND, C_NETLISTEN and C_NETACCEPT) is mapped to real TCP sockets on the PC.

- Up to 4 sockets at a time, as on the real board. Socket 0 in the table is used for DNS answers.
- The socket table at &FE00 (status, bytes waiting, IP and port) is kept up to date while a program waits in a loop. It is refreshed before every M4 command and at most once per millisecond from the CPC's I/O activity, so busy-wait loops like Duke's examples see changes without extra commands.
- `C_NETHOSTIP` resolves names in the background. Status 5 means busy, and the IP appears in socket 0 when it is ready.
- `C_NETACCEPT` puts the incoming connection in the listening socket's slot, as the M4 firmware does.
- Turning WiFi off in the Options panel, resetting the CPC, or loading a snapshot closes every socket.
- Duke's `tcpc.bin` (client) and `tcpserv.bin` (server, port 4660) from the M4 examples work. The CPC can talk to programs on the PC through 127.0.0.1.

**`.dsk` images on the SD card:** a `.dsk` works like a folder. `|CD,"GAME.DSK"` goes into it, and `|CD,".."` comes back out.

- Inside it, `CAT`, `|DIR`, `|LS`, `LOAD`, `RUN`, `SAVE`, `|ERA` and `|REN` work on the files in the image. `|FCP` copies files into or out of an image. Paths can go through an image, as in `RUN"/GAMES/GAME.DSK/LOADER"`.
- `SAVE` writes into the image and saves the `.dsk` file on the PC straight away. A file that does not fit gives an error, and nothing is written.
- `|DSKX,"GAME.DSK","FOLDER"` copies every file of an image into a folder and makes the folder if needed.
- The BIOS sector commands (&84 read sector, &85 write sector) work on the image that is the current directory, through `C_READSECTOR` and `C_WRITESECTOR`. Sectors are found by their ID, wherever they are on the track.
- Standard (`MV - CPC`) and extended (`EXTENDED CPC DSK`) images are supported. Files use the AMSDOS formats: Data (sectors &C1-&C9), System (&41-&49) and IBM (&01-&08).
- `CAT` hides system files, as AMSDOS does. They still load. Files of every user number are listed, and a file is opened from user 0 first.
- A soft reset keeps the current directory. A hard reset (power off and on) goes back to the SD root.

## Not emulated yet

- **UDP sockets.** Every socket is TCP, whatever type the program asks for.
- **X-Mem at the same time.** RVM's X-Mem maps its own ROMs over upper ROM 6, so the M4 disappears while an X-Mem is attached. Use one or the other.
- **`.dsk` details.** Only side A of double-sided images is used. Format track (BIOS &86) is not passed to the board by the ROM, so it does nothing. Images with their own file system (CP/M Plus discs with 2K blocks, ROMDOS, PARADOS) can be entered and read sector by sector, but their files are not listed.
- `|ROMUP`/`|ROMSET`, which write `m4/romslots.bin`, `|SNA` and the M4 web UI.
- **Files open while a session is saved.** They are not reopened when the session resumes.
- **`SAVE"NAME"` without an extension** creates the file `NAME`. Real AMSDOS would add `.BAS` here. `LOAD"NAME"` still finds both.

## Test

`test/harness.c` loads the native library with a fake RVM machine and sends the same port sequences the ROM sends. It checks mapping, listings, open/read/write, `cd`, the network commands, sockets (client, refused connect, server with bind/listen/accept, the 4-socket limit, DNS), `|HTTPMEM`, `.dsk` images (it makes a standard Data-format image and an extended System-format image, then tests `|CD`, `CAT`, reading across directory entries, sector read/write, `SAVE`, `|REN`, `|ERA`, `|FCP`, `|DSKX` and a full disc) and changing the SD folder. The socket tests use local TCP servers on 127.0.0.1. The `|HTTPGET`, `|HTTPMEM` and DNS tests use example.com, so they need an internet connection.

The SD folder must contain `HELLO.TXT` (6 bytes), `NOTEPAD.BIN`, `A long file name.txt` and a `GAMES` folder.

Windows:

```
cl test\harness.c
harness.exe build\m4rvm.dll M4ROM.ROM <sd folder>
```

Linux (on a case-sensitive file system this also tests that CPC names match host names regardless of case):

```
gcc -shared -fPIC -fvisibility=hidden -o m4rvm.so src/m4rvm.c -ldl -lpthread
gcc -o harness test/harness.c -ldl -lpthread
./harness ./m4rvm.so M4ROM.ROM <sd folder>
```
