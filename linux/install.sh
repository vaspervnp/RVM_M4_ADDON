#!/usr/bin/env bash
# M4 Board addon for Retro Virtual Machine 2.x - Linux installer.
#
#   ./install.sh               find RVM and install the addon
#   ./install.sh --uninstall   remove it again
#
# Options:
#   --rom FILE       install this M4 ROM (M4ROM.ROM) instead of the one in the package
#   --no-machine     do not add an Amstrad CPC 6128 with an M4 to RVM's machine list
#   --machine-dir D  where that machine and its SD card folder go (default: ~/M4 Board)
#   --lua-dir D      where RVM's LuaJIT looks for modules (default: /usr/local/share/lua/5.1)
#   --force          install even if RVM is not found, or while it is running
#
# The release package includes the M4 ROM. A package built without it asks for M4ROM.ROM
# (from Duke's M4 Board firmware download); an update then keeps the ROM already installed.
#
# RVM on Linux has no addon folder of its own: its LuaJIT searches the standard module folder
# /usr/local/share/lua/5.1, so the addon goes there (with sudo). RVM loads the addon at startup
# only through a machine in its list that has an M4, so the installer adds one; the uninstaller
# turns M4 machines back into stock CPCs, because RVM cannot open them without the addon.
set -euo pipefail

VERSION=1.2.0
REL=rvm/machine/amstradcpc
ADDON_REL=$REL/devices/misc

action=install
machine=1
force=0
lua_dir=/usr/local/share/lua/5.1
machine_dir=
rom=

while [ $# -gt 0 ]; do
  case "$1" in
    --uninstall) action=uninstall ;;
    --no-machine) machine=0 ;;
    --force) force=1 ;;
    --lua-dir) lua_dir=${2:?}; shift ;;
    --machine-dir) machine_dir=${2:?}; shift ;;
    --rom) rom=${2:?}; shift ;;
    -h|--help) sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "Unknown option: $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done

say() { printf '%s\n' "$*"; }
die() { printf 'M4 Board setup: %s\n' "$*" >&2; exit 1; }

# The user whose RVM settings we change, also when run with sudo
if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
  user=$SUDO_USER
  home=$(getent passwd "$user" | cut -d: -f6)
else
  user=$(id -un)
  home=$HOME
fi
as_user() { if [ "$(id -un)" = "$user" ]; then "$@"; else sudo -u "$user" -- "$@"; fi; }
[ -n "$machine_dir" ] || machine_dir="$home/M4 Board"
cfg="${RVM_CONFIG_DIR:-$home/.config/Retro Virtual Machine v2.x}" # RVM's settings (machine list)
list="$cfg/machines.lson"
addon="$lua_dir/$ADDON_REL/m4"
marker="$addon/setup-machine.txt"
manifest="$addon/installed-files.txt"

# Root only where needed
priv() { if [ -w "$1" ] || { [ ! -e "$1" ] && [ -w "$(dirname "$1")" ]; }; then shift; "$@"; else shift; sudo -- "$@"; fi; }

# ------------------------------------------------------------------ finding RVM
rvm_running() { pgrep -f '(^|/)RetroVirtualMachine([[:space:]]|$)' >/dev/null 2>&1; }

find_rvm() {
  local p c
  # 1. a running RVM
  for p in $(pgrep -f '(^|/)RetroVirtualMachine([[:space:]]|$)' 2>/dev/null); do
    c=$(readlink -f "/proc/$p/exe" 2>/dev/null || true)
    [ -n "$c" ] && [ -x "$c" ] && { say "$c (running)"; return 0; }
  done
  # 2. on the PATH
  c=$(command -v RetroVirtualMachine 2>/dev/null || true)
  [ -n "$c" ] && { say "$(readlink -f "$c")"; return 0; }
  # 3. desktop entries (the .deb package installs one)
  for p in /usr/share/applications/*.desktop /usr/local/share/applications/*.desktop "$home"/.local/share/applications/*.desktop; do
    [ -f "$p" ] || continue
    c=$(sed -n 's/^Exec=//p' "$p" | head -1 | awk '{print $1}' | tr -d '"')
    case "$c" in *[Rr]etro[Vv]irtual[Mm]achine*) [ -x "$c" ] && { say "$c"; return 0; } ;; esac
  done
  # 4. common folders, and an AppImage or unpacked build in the home folder
  for c in /usr/bin/RetroVirtualMachine /usr/local/bin/RetroVirtualMachine /opt/*/RetroVirtualMachine \
           "$home"/.local/bin/RetroVirtualMachine; do
    [ -x "$c" ] && { say "$c"; return 0; }
  done
  c=$(find "$home" -maxdepth 3 -type f -iname 'RetroVirtualMachine*' -perm -u+x 2>/dev/null | head -1)
  [ -n "$c" ] && { say "$c"; return 0; }
  return 1
}

# ------------------------------------------------------------------ RVM's machine list (lson)
# The list is { 'path', 'path' } with \ and ' escaped by a backslash, one entry per line.
read_list() {
  [ -f "$list" ] || return 0
  tr -d '\r' < "$list" | awk -v q="'" '
    {
      s = $0
      i = index(s, q); if (!i) next
      s = substr(s, i + 1)
      out = ""
      for (k = 1; k <= length(s); k++) {
        ch = substr(s, k, 1)
        if (ch == "\\" && k < length(s)) { k++; out = out substr(s, k, 1); continue }
        if (ch == q) break
        out = out ch
      }
      print out
    }'
}

lson_str() { printf "'%s'" "$(printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e "s/'/\\\\'/g")"; }

write_list() { # paths, one per line, on stdin
  local tmp body
  as_user mkdir -p "$cfg"
  body=$(while IFS= read -r p; do [ -n "$p" ] && printf '  %s\n' "$(lson_str "$p")"; done)
  if [ -n "$body" ]; then
    body=$(printf '%s\n' "$body" | sed '$!s/$/,/')
  fi
  tmp=$(printf '{\n%s\n}' "$body")
  printf '%s' "$tmp" | as_user tee "$list" >/dev/null
}

is_m4_machine() { [ -f "$1" ] && grep -q -E "\.amstradcpc\.(m4\.|devices\.misc\.m4')" "$1"; }

# Take the M4 device and the wrapper class out of one machine file (keeps a .m4bak copy)
remove_m4_from() {
  local f=$1 out
  out=$(tr -d '\r' < "$f" | awk -v q="'" '
    { line[++n] = $0 }
    END {
      changed = 0
      while (1) {
        at = 0
        for (k = 1; k <= n; k++)
          if (line[k] ~ ("^[ \t]*class : " q "rvm\\.machine\\.amstradcpc\\.devices\\.misc\\.m4" q ",?[ \t]*$")) { at = k; break }
        if (!at) break
        match(line[at], /^[ \t]*/); ind = RLENGTH - 2; if (ind < 0) ind = 0
        pad = sprintf("%" ind "s", "")
        s = at; while (s > 1 && line[s] != pad "{") s--
        e = at; while (e < n && line[e] !~ ("^" pad "},?[ \t]*$")) e++
        if (line[s] != pad "{" || line[e] !~ ("^" pad "},?[ \t]*$")) { print "LAYOUT" > "/dev/stderr"; exit 3 }
        comma = (line[e] ~ /,[ \t]*$/)
        m = 0
        for (k = 1; k <= n; k++) if (k < s || k > e) nl[++m] = line[k]
        n = m; for (k = 1; k <= n; k++) line[k] = nl[k]
        if (!comma && s > 1 && line[s - 1] == pad "},") line[s - 1] = pad "}"
        changed = 1
      }
      for (k = 1; k <= n; k++)
        if (gsub(q "rvm\\.machine\\.amstradcpc\\.m4\\.", q "rvm.machine.amstradcpc.", line[k])) changed = 1
      if (!changed) exit 4
      for (k = 1; k <= n; k++) print line[k]
    }') || {
    local rc=$?
    [ $rc -eq 4 ] && return 0
    say "  could not change $f (unexpected layout), left as it is"; return 0
  }
  as_user cp -f "$f" "$f.m4bak"
  printf '%s\n' "$out" | as_user tee "$f" >/dev/null
  say "  removed the M4 from $f (copy kept as $f.m4bak)"
}

register_machine() {
  local existing f sd
  existing=$(read_list | while IFS= read -r p; do is_m4_machine "$p" && { printf '%s\n' "$p"; break; }; done || true)
  if [ -n "$existing" ]; then say "RVM already has a machine with an M4: $existing"; return 0; fi
  f="$machine_dir/Amstrad CPC 6128 M4.rvm"
  sd="$machine_dir/sd"
  as_user mkdir -p "$sd"
  if [ ! -f "$f" ]; then
    printf '%s\n' "{" \
      "  class : 'rvm.machine.amstradcpc.m4.cpc6128'," \
      "  devices : {" \
      "    {" \
      "      class : 'rvm.machine.amstradcpc.devices.misc.m4'," \
      "      sd : $(lson_str "$sd")," \
      "      wifi : true," \
      "      netName : 'CPC6128'" \
      "    }" \
      "  }" \
      "}" | as_user tee "$f" >/dev/null
  fi
  if ! read_list | grep -qxF -- "$f"; then
    { read_list; printf '%s\n' "$f"; } | write_list
  fi
  printf '%s\n' "$f" | priv "$marker" tee "$marker" >/dev/null
  say "Added $f to RVM's machine list"
}

unregister_machines() {
  local created="" p keep="" changed=0
  [ -f "$marker" ] && created=$(head -1 "$marker")
  while IFS= read -r p; do
    if [ -n "$created" ] && [ "$p" = "$created" ]; then
      as_user rm -f -- "$p"
      say "  removed $p from RVM's machine list"
      changed=1
      continue
    fi
    is_m4_machine "$p" && remove_m4_from "$p"
    keep+="$p"$'\n'
  done < <(read_list)
  if [ $changed -eq 1 ]; then printf '%s' "$keep" | write_list; fi
}

# ------------------------------------------------------------------ install / uninstall
check_closed() {
  if rvm_running && [ $force -eq 0 ]; then
    die "Retro Virtual Machine is running. Close it first (it rewrites its machine list when it exits)."
  fi
}

here=$(cd "$(dirname "$0")" && pwd)
self="$here/$(basename "$0")"

if [ "$action" = install ]; then
  say "M4 Board $VERSION for Retro Virtual Machine 2.x"
  if rvm=$(find_rvm); then
    say "Found Retro Virtual Machine: $rvm"
  elif [ $force -eq 1 ]; then
    say "Retro Virtual Machine was not found; installing anyway (--force)."
  else
    die "Retro Virtual Machine was not found. Install it first (retrovirtualmachine.org), or use --force."
  fi
  check_closed
  [ -f "$here/lua/$ADDON_REL/m4.lua" ] && [ -f "$here/lua/$ADDON_REL/m4/m4rvm.so" ] ||
    die "the addon files are missing next to install.sh (lua/...)"
  # The library must be for this CPU, or RVM cannot load it (byte 18 of an ELF file: 3e = x86-64, b7 = ARM64)
  case "$(uname -m):$(od -An -tx1 -j18 -N1 "$here/lua/$ADDON_REL/m4/m4rvm.so" | tr -d ' ')" in
    x86_64:3e|aarch64:b7|arm64:b7) ;;
    x86_64:*) die "this package is for the Raspberry Pi. On this PC use the one without arm64 in its name." ;;
    aarch64:*|arm64:*) die "this package is for x86-64 PCs. On a Raspberry Pi use the one with arm64 in its name." ;;
    *) die "this computer's CPU ($(uname -m)) is not supported: RVM and this addon need a 64-bit system." ;;
  esac
  # The ROM: --rom, else one in the package, else the installed one, else ask
  packed="$here/lua/$ADDON_REL/m4/M4ROM.ROM"
  if [ -z "$rom" ]; then
    if [ -f "$packed" ]; then rom=$packed
    elif [ -f "$addon/M4ROM.ROM" ]; then rom=$addon/M4ROM.ROM; say "Keeping the installed M4 ROM"
    elif [ -t 0 ]; then
      say "The M4 Board needs its ROM, M4ROM.ROM, which is not in this package."
      say "It comes with Duke's M4 Board firmware download."
      read -r -e -p "Path to M4ROM.ROM: " rom
      rom=${rom/#\~/$home}
    fi
  fi
  [ -n "$rom" ] || die "the M4 ROM is needed: run again with --rom /path/to/M4ROM.ROM"
  [ -f "$rom" ] || die "ROM not found: $rom"
  [ "$(wc -c < "$rom")" -eq 16384 ] && [ "$(head -c 1 "$rom" | od -An -tu1 | tr -d ' ')" = 1 ] ||
    die "not an M4 ROM (it should be a 16K background ROM): $rom"
  rom=$(readlink -f "$rom")

  say "Installing into $lua_dir"
  priv "$lua_dir" mkdir -p "$lua_dir"
  files=$(cd "$here/lua" && find rvm -type f | sort)
  while IFS= read -r f; do
    priv "$lua_dir" install -D -m 644 "$here/lua/$f" "$lua_dir/$f"
  done <<< "$files"
  if [ "$rom" != "$(readlink -f "$addon/M4ROM.ROM" 2>/dev/null || true)" ]; then
    priv "$addon" install -m 644 "$rom" "$addon/M4ROM.ROM"
  fi
  priv "$addon" install -m 755 "$self" "$addon/install.sh"
  [ -f "$here/README.md" ] && priv "$addon" install -m 644 "$here/README.md" "$addon/README.md"
  { printf '%s\n' "$files"; printf '%s\n' "$ADDON_REL/m4/M4ROM.ROM" "$ADDON_REL/m4/install.sh" "$ADDON_REL/m4/README.md"; } | sort -u |
    priv "$manifest" tee "$manifest" >/dev/null
  if [ $machine -eq 1 ]; then register_machine; fi
  say ""
  say "Done. Start Retro Virtual Machine: a CPC 464/664/6128 now has Expansions > M4 Board in its"
  say "device list. To uninstall: $addon/install.sh --uninstall"
else
  [ -f "$manifest" ] || die "the M4 Board addon is not installed in $lua_dir"
  check_closed
  say "Taking the M4 out of RVM's machines"
  unregister_machines
  say "Removing the addon from $lua_dir"
  while IFS= read -r f; do
    [ -n "$f" ] && priv "$lua_dir/$f" rm -f -- "$lua_dir/$f"
  done < "$manifest"
  priv "$marker" rm -f -- "$marker" "$manifest"
  # empty folders the addon created
  for d in "$addon" "$lua_dir/$REL/m4/cpc464" "$lua_dir/$REL/m4/cpc6128" "$lua_dir/$REL/m4" \
           "$lua_dir/$ADDON_REL" "$lua_dir/$REL/devices" "$lua_dir/$REL" "$lua_dir/rvm/machine" "$lua_dir/rvm"; do
    [ -d "$d" ] && priv "$d" rmdir --ignore-fail-on-non-empty -- "$d"
  done
  say "Done. The SD card folders were kept."
fi
