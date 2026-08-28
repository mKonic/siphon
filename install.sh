#!/bin/sh
# siphon - build and install from a clone
#
# Two ways to install, and the default is the one that suits a clone you intend
# to keep pulling:
#
#   linked (default)  the prefix gets symlinks into this clone's bin/Release/,
#                     so `git pull && make -C build config=release` is live with
#                     no reinstall step. The clone becomes load-bearing -- move
#                     or delete it and the links dangle.
#   --copy            independent copies, so the clone is disposable. Every
#                     update needs this script run again.
#
# Installs under ~/.local by default and asks for no privilege. siphon needs
# none to run: it is a per-user tool that writes to one user's Downloads
# directory, holds one user's session cookies, and is driven by one user's
# browser. There is nothing here a second user on the machine should inherit.
# Pass --system, or run this as root, when you want a shared prefix anyway.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$here"

mode=link
prefix=
destdir=
want_gui=auto
run_tests=1
run_build=1
action=install
jobs=$(nproc 2>/dev/null || echo 4)

host_id=com.siphon.host

if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
	c_bold=$(printf '\033[1m'); c_red=$(printf '\033[31m')
	c_yellow=$(printf '\033[33m'); c_green=$(printf '\033[32m')
	c_dim=$(printf '\033[2m'); c_off=$(printf '\033[0m')
else
	c_bold=; c_red=; c_yellow=; c_green=; c_dim=; c_off=
fi

say()  { printf '%s\n' "$*"; }
step() { printf '%s==>%s %s\n' "$c_bold" "$c_off" "$*"; }
warn() { printf '%s warning %s %s\n' "$c_yellow" "$c_off" "$*" >&2; }
die()  { printf '%s error   %s %s\n' "$c_red" "$c_off" "$*" >&2; exit 1; }

usage() {
	cat <<EOF
siphon installer

  ./install.sh [options]

  --copy           install copies instead of symlinks into bin/Release
  --prefix DIR     install under DIR (default: ~/.local, or /usr/local as root)
  --system         shorthand for --prefix /usr/local
  --destdir DIR    stage every file under DIR instead of installing it, for a
                   package build. Implies --copy and system scope, and runs no
                   systemctl.
  --no-gui         skip the Qt6 desktop app even if Qt6 is present
  --skip-build     install what is already in bin/Release, do not build
  --skip-tests     do not run the unit suite before installing
  --uninstall      remove what a previous run installed
  -j N             parallel build jobs (default: $jobs)
  -h, --help       this

The default is a linked install: symlinks into this clone's bin/Release, so a
later 'git pull && make -C build config=release' takes effect immediately.

The extension is always copied rather than linked, in both modes -- see the
comment above the extension step for why.
EOF
}

while [ $# -gt 0 ]; do
	case $1 in
	--copy)       mode=copy ;;
	--link)       mode=link ;;
	--prefix)     [ $# -ge 2 ] || die "--prefix needs a directory"; prefix=$2; shift ;;
	--prefix=*)   prefix=${1#--prefix=} ;;
	--system)     prefix=/usr/local ;;
	--destdir)    [ $# -ge 2 ] || die "--destdir needs a directory"; destdir=$2; shift ;;
	--destdir=*)  destdir=${1#--destdir=} ;;
	--no-gui)     want_gui=no ;;
	--skip-build) run_build=0 ;;
	--skip-tests) run_tests=0 ;;
	--uninstall)  action=uninstall ;;
	-j)           [ $# -ge 2 ] || die "-j needs a count"; jobs=$2; shift ;;
	-j*)          jobs=${1#-j} ;;
	-h|--help)    usage; exit 0 ;;
	*)            die "unknown option: $1 (try --help)" ;;
	esac
	shift
done

if [ -z "$prefix" ]; then
	if [ "$(id -u)" -eq 0 ]; then prefix=/usr/local; else prefix=$HOME/.local; fi
fi
# Make it absolute before anything compares it against $HOME.
case $prefix in
/*) ;;
*)  prefix=$(CDPATH= cd -- "$(dirname -- "$prefix")" 2>/dev/null && pwd)/$(basename -- "$prefix") \
        || die "cannot resolve --prefix $prefix" ;;
esac

# ------------------------------------------------------------------- scope
#
# siphon has three kinds of installed file and only one of them belongs to the
# prefix. Binaries do. The systemd *user* units and the browsers' native
# messaging manifests are read from fixed locations that differ depending on
# whether this install is for one user or for everyone, and getting that wrong
# is the failure mode this whole script exists to avoid: a manifest under
# /root/.config after a `sudo ./install.sh --system` is invisible to every real
# user, and Chrome reports it as "Specified native messaging host not found",
# which reads like a broken extension.
if [ -n "$destdir" ]; then
	# Staging a package. Nothing may land in $HOME -- the files belong to
	# whoever installs the package later, not to whoever built it -- and a
	# symlink into the build tree would be a dangling link on their machine.
	scope=system
	mode=copy
else
	case $prefix in
	"$HOME"/*|"$HOME") scope=user ;;
	*)                 scope=system ;;
	esac
fi

bindir=$destdir$prefix/bin
appdir=$destdir$prefix/share/applications
icondir=$destdir$prefix/share/icons/hicolor/128x128/apps
sharedir=$destdir$prefix/share/siphon
licensedir=$destdir$prefix/share/licenses/siphon

if [ "$scope" = user ]; then
	unitdir=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
	statedir=${XDG_STATE_HOME:-$HOME/.local/state}/siphon
	# Chrome and its relatives each read their own directory. Writing into
	# every one that exists is cheaper than asking which browser is in use.
	browser_dirs="\
${XDG_CONFIG_HOME:-$HOME/.config}/google-chrome/NativeMessagingHosts
${XDG_CONFIG_HOME:-$HOME/.config}/chromium/NativeMessagingHosts
${XDG_CONFIG_HOME:-$HOME/.config}/BraveSoftware/Brave-Browser/NativeMessagingHosts
${XDG_CONFIG_HOME:-$HOME/.config}/microsoft-edge/NativeMessagingHosts
${XDG_CONFIG_HOME:-$HOME/.config}/vivaldi/NativeMessagingHosts"
else
	unitdir=$destdir/etc/systemd/user
	statedir=
	# Only the two system-wide locations that are actually documented. A
	# guessed path for some other Chromium build would produce a file nothing
	# reads and an install that looks complete -- the per-user install is the
	# honest answer for those, and the epilogue says so.
	browser_dirs="\
$destdir/etc/opt/chrome/native-messaging-hosts
$destdir/etc/chromium/native-messaging-hosts"
fi

# What goes *inside* generated files -- unit ExecStart, .desktop Exec, the host
# manifest's `path` -- is the installed location, never the staging one. A
# package whose files point into some build machine's pkgdir is the classic way
# to ship something that works for exactly one person.
run_bindir=$prefix/bin
run_sharedir=$prefix/share/siphon

# ------------------------------------------------------------------ privilege
#
# Only escalate for a prefix we cannot write, and only for the steps that write
# to it. Building and testing stay unprivileged regardless -- a build run as
# root leaves a root-owned obj/ and bin/ in the clone that the next ordinary
# `make` cannot overwrite.
as_root=
if ! mkdir -p "$bindir" 2>/dev/null || [ ! -w "$bindir" ]; then
	command -v sudo >/dev/null 2>&1 \
		|| die "$prefix is not writable and sudo is not installed"
	as_root=sudo
	step "$prefix needs root; sudo will be used for the install steps only"
	sudo mkdir -p "$bindir"
fi

run() {
	if [ -n "$as_root" ]; then sudo "$@"; else "$@"; fi
}

# systemctl is skipped wholesale by tests/install-test.sh, which runs this
# script against a throwaway HOME. Touching the real session's systemd from a
# test would leave units pointing into a temporary directory.
systemd_ok() {
	[ "${SIPHON_INSTALL_NO_SYSTEMD:-0}" != 1 ] && [ -z "$destdir" ] \
		&& [ "$scope" = user ] && command -v systemctl >/dev/null 2>&1
}

# ------------------------------------------------------------------ uninstall

if [ "$action" = uninstall ]; then
	step "removing from $prefix"

	if systemd_ok; then
		systemctl --user disable --now siphond.socket siphond.service \
			>/dev/null 2>&1 || true
	fi

	for f in "$bindir/siphond" "$bindir/siphon" "$bindir/siphon-host" \
	         "$bindir/siphon-gui" \
	         "$unitdir/siphond.service" "$unitdir/siphond.socket" \
	         "$appdir/siphon.desktop" "$icondir/siphon.png"; do
		if [ -e "$f" ] || [ -L "$f" ]; then
			run rm -f "$f"
			say "  removed  $f"
		fi
	done

	for dir in $browser_dirs; do
		if [ -e "$dir/$host_id.json" ]; then
			run rm -f "$dir/$host_id.json"
			say "  removed  $dir/$host_id.json"
		fi
	done

	if [ -e "$sharedir/extension" ] || [ -L "$sharedir/extension" ]; then
		run rm -rf "$sharedir/extension"
		say "  removed  $sharedir/extension"
	fi
	run rmdir "$sharedir" 2>/dev/null || true

	if [ -e "$licensedir/COPYING" ]; then
		run rm -f "$licensedir/COPYING"
		say "  removed  $licensedir/COPYING"
	fi
	run rmdir "$licensedir" 2>/dev/null || true

	if systemd_ok; then systemctl --user daemon-reload >/dev/null 2>&1 || true; fi
	command -v update-desktop-database >/dev/null 2>&1 \
		&& run update-desktop-database "$appdir" 2>/dev/null || true

	say "${c_green}done${c_off} — the clone itself is untouched"
	if [ -n "$statedir" ] && [ -d "$statedir" ]; then
		say "  ${c_dim}left alone: $statedir (unfinished downloads)${c_off}"
		say "  ${c_dim}left alone: ~/.config/siphon (the extension key)${c_off}"
	fi
	exit 0
fi

# ---------------------------------------------------------------- dependencies

# Names verified against Arch; the others are best effort, and a wrong one shows
# up as your package manager complaining rather than as a silent failure.
distro_install_line() {
	id=; like=
	if [ -r /etc/os-release ]; then
		id=$(. /etc/os-release 2>/dev/null; printf '%s' "${ID:-}")
		like=$(. /etc/os-release 2>/dev/null; printf '%s' "${ID_LIKE:-}")
	fi
	case " $id $like " in
	*arch*|*cachyos*|*manjaro*)
		printf 'sudo pacman -S --needed base-devel premake curl zlib python qt6-base yt-dlp' ;;
	*debian*|*ubuntu*)
		printf 'sudo apt install build-essential premake4 libcurl4-openssl-dev zlib1g-dev python3 qt6-base-dev yt-dlp' ;;
	*fedora*|*rhel*|*centos*)
		printf 'sudo dnf install gcc-c++ make premake libcurl-devel zlib-devel python3 qt6-qtbase-devel yt-dlp' ;;
	*suse*)
		printf 'sudo zypper install gcc-c++ make premake libcurl-devel zlib-devel python3 qt6-base-devel yt-dlp' ;;
	*)
		printf 'install: a C++23 compiler, make, premake5, libcurl and zlib development files, python3 (and qt6-base for the desktop app)' ;;
	esac
}

if [ "$run_build" -eq 1 ]; then
	step "checking dependencies"

	missing=
	command -v make      >/dev/null 2>&1 || missing="$missing make"
	command -v premake5  >/dev/null 2>&1 || missing="$missing premake5"
	# The extension's manifest is stamped with the build number by
	# scripts/pack-extension.sh, which is python. Without it the browser half
	# installs with whatever version string was last committed, and the
	# "which of your two halves is stale" message -- the entire reason the
	# build number exists -- starts lying.
	command -v python3   >/dev/null 2>&1 || missing="$missing python3"

	cxx=${CXX:-}
	if [ -z "$cxx" ]; then
		for candidate in g++ clang++ c++; do
			if command -v "$candidate" >/dev/null 2>&1; then cxx=$candidate; break; fi
		done
	fi
	[ -n "$cxx" ] || missing="$missing a-C++23-compiler"

	if command -v pkg-config >/dev/null 2>&1; then
		pkg-config --exists libcurl 2>/dev/null || missing="$missing libcurl"
		# zlib is for the test server only -- it has to be able to gzip a
		# *range* response -- so it is only required when the tests will run.
		if [ "$run_tests" -eq 1 ]; then
			pkg-config --exists zlib 2>/dev/null || missing="$missing zlib"
		fi
	else
		warn "pkg-config is not installed; libcurl cannot be checked for here"
	fi

	if [ -n "$missing" ]; then
		say ""
		die "missing build dependencies:$missing

  $(distro_install_line)"
	fi
	say "  build deps   ${c_green}ok${c_off}"

	# C++23 is not optional: the engine uses std::expected and std::format
	# throughout, and a compiler without them fails hundreds of lines in with
	# an error that names a header rather than the version.
	if [ -n "$cxx" ] && ! printf '#include <expected>\n#include <format>\nint main(){}\n' \
			| "$cxx" -std=c++23 -x c++ - -o /dev/null 2>/dev/null; then
		die "$cxx cannot build C++23 (<expected> and <format> are required)

  $(distro_install_line)"
	fi
	say "  c++23        ${c_green}ok${c_off} ${c_dim}($cxx)${c_off}"

	# Runtime, not build time: siphond looks yt-dlp up every time rather than
	# caching it, so installing it later takes effect with no reinstall here.
	if command -v yt-dlp >/dev/null 2>&1; then
		say "  yt-dlp       ${c_green}ok${c_off}"
	else
		say "  yt-dlp       ${c_dim}absent, media pages will be refused${c_off}"
	fi
fi

# The desktop app is optional and its absence is not an error: premake drops the
# project when Qt6 is missing, and refusing to install anything because a GUI is
# missing would be the wrong trade on a headless machine.
gui=no
if [ "$want_gui" != no ]; then
	if pkg-config --exists Qt6Widgets Qt6DBus Qt6Network 2>/dev/null; then
		gui=yes
		[ "$run_build" -eq 1 ] && \
			say "  qt6          ${c_green}ok${c_off} ${c_dim}(building the desktop app too)${c_off}"
	elif [ "$run_build" -eq 0 ] && [ -x bin/Release/siphon-gui ]; then
		gui=yes   # not building, but a previous build left one
	elif [ "$run_build" -eq 1 ]; then
		say "  qt6          ${c_dim}absent, no desktop app${c_off}"
	fi
elif [ "$run_build" -eq 1 ]; then
	say "  qt6          ${c_dim}skipped (--no-gui)${c_off}"
fi

# ---------------------------------------------------------------------- build

if [ "$run_build" -eq 1 ]; then
	# premake bakes the file list into the generated makefiles, so a new source
	# file is silently not compiled until this is re-run. It is cheap; always
	# run it.
	step "generating the build"
	premake5 gmake >/dev/null

	step "building with -j$jobs"
	if [ "$gui" = no ] && [ "$want_gui" = no ]; then
		# Name the projects rather than building everything: `all` would build
		# siphon-gui too when Qt6 happens to be installed and --no-gui was
		# asked for.
		make -C build -j"$jobs" config=release \
			siphon-core siphond siphon-host siphon-cli siphon-tests
	else
		make -C build -j"$jobs" config=release
	fi
fi

for b in siphond siphon siphon-host; do
	[ -x "bin/Release/$b" ] || die "bin/Release/$b is missing -- build first:
    premake5 gmake && make -C build -j$jobs config=release"
done
[ -x bin/Release/siphon-gui ] || gui=no

# The unit suite is hermetic -- it redirects HOME and XDG_STATE_HOME at its own
# temporary directories and serves every request from a test server in-process
# -- so there is no good reason to install past a failure. It means this machine
# builds a siphon that does not work.
if [ "$run_tests" -eq 1 ]; then
	step "running the unit suite"
	[ -x bin/Release/siphon-tests ] || die "bin/Release/siphon-tests is missing"
	./bin/Release/siphon-tests
fi

# -------------------------------------------------------------------- install

step "installing to $prefix ${c_dim}($mode, $scope scope)${c_off}"
run mkdir -p "$bindir" "$unitdir" "$sharedir"

install_one() {
	src=$1 dst=$2
	if [ "$mode" = link ]; then
		run ln -sfn "$src" "$dst"
		say "  linked   $dst ${c_dim}-> $src${c_off}"
	else
		run install -m755 "$src" "$dst"
		say "  copied   $dst"
	fi
}

install_one "$here/bin/Release/siphond"     "$bindir/siphond"
install_one "$here/bin/Release/siphon"      "$bindir/siphon"
install_one "$here/bin/Release/siphon-host" "$bindir/siphon-host"
[ "$gui" = yes ] && install_one "$here/bin/Release/siphon-gui" "$bindir/siphon-gui"

# --- systemd units ---------------------------------------------------------
#
# ExecStart is rewritten to the real prefix rather than left as the packaged
# %h/.local/bin: a unit that names a binary which is not there fails at start
# with "No such file or directory" and nothing in the message mentions the
# prefix that was actually asked for. Always a real file, never a link -- the
# path inside it is what has to point at the install, not the file itself.
step "systemd units"
for unit in siphond.socket siphond.service; do
	tmp=$(mktemp)
	sed "s|^ExecStart=.*|ExecStart=$run_bindir/siphond|" "packaging/$unit" > "$tmp"
	run install -m644 "$tmp" "$unitdir/$unit"
	rm -f "$tmp"
	say "  unit     $unitdir/$unit"
done

# --- the extension ---------------------------------------------------------
#
# Copied rather than linked, in both modes, and this is deliberate. Installing
# stamps the build number into the copy's manifest.json and service worker; done
# to the clone that would dirty the working tree, and `git describe --dirty` --
# which is where the next build number comes from -- would then report every
# subsequent build as dirty. The stamp would be poisoning the thing it is made
# of. So the browser half is a copy, and updating it means re-running this.
# The GPL asks that a copy travel with the binaries, and a package built with
# --destdir has nowhere else to get one.
step "licence"
run mkdir -p "$licensedir"
run cp "$here/COPYING" "$licensedir/COPYING"
say "  installed $licensedir/COPYING"

step "extension"
run rm -rf "$sharedir/extension"
run cp -r "$here/extension" "$sharedir/extension"
if [ -n "$as_root" ]; then
	# --stamp-only rewrites files in place, so it needs the same privilege the
	# copy did.
	sudo ./scripts/pack-extension.sh --stamp-only "$sharedir/extension" >/dev/null
else
	./scripts/pack-extension.sh --stamp-only "$sharedir/extension" >/dev/null
fi
say "  unpacked $sharedir/extension"

# --- native messaging manifests --------------------------------------------
#
# allowed_origins cannot contain a wildcard, so it names the one extension id --
# which is stable only because manifest.json pins the public key.
ext_id=$(cat packaging/extension-id.txt)
wrote_manifest=0
for dir in $browser_dirs; do
	parent=$(dirname "$dir")
	# In user scope the parent existing is what says "this browser is
	# installed"; in system scope the parents are ours to create.
	if [ "$scope" = user ] && [ ! -d "$parent" ]; then continue; fi
	run mkdir -p "$dir"
	tmp=$(mktemp)
	cat > "$tmp" <<EOF
{
  "name": "$host_id",
  "description": "siphon download manager",
  "path": "$run_bindir/siphon-host",
  "type": "stdio",
  "allowed_origins": [
    "chrome-extension://$ext_id/"
  ]
}
EOF
	run install -m644 "$tmp" "$dir/$host_id.json"
	rm -f "$tmp"
	say "  host     $dir/$host_id.json"
	wrote_manifest=1
done
[ "$wrote_manifest" -eq 1 ] || warn "no browser directory found; the extension will not be able to reach siphond"

# --- desktop entry ---------------------------------------------------------
if [ "$gui" = yes ]; then
	run mkdir -p "$appdir" "$icondir"

	# The icon is drawn in code rather than shipped as a file, so something has
	# to write it out: a .desktop entry naming an icon that does not exist gets
	# a blank square in the launcher and no error anywhere.
	tmp=$(mktemp)
	if "$here/bin/Release/siphon-gui" --write-icon "$tmp" 2>/dev/null && [ -s "$tmp" ]; then
		run install -m644 "$tmp" "$icondir/siphon.png"
		say "  icon     $icondir/siphon.png"
	else
		warn "siphon-gui could not write its icon; the launcher entry will be blank"
	fi
	rm -f "$tmp"

	# An absolute Exec rather than the bare name the packaged entry carries: a
	# session's PATH is not the shell's, and ~/.local/bin is not always on it.
	tmp=$(mktemp)
	sed "s|^Exec=siphon-gui|Exec=$run_bindir/siphon-gui|" packaging/siphon.desktop > "$tmp"
	run install -m644 "$tmp" "$appdir/siphon.desktop"
	rm -f "$tmp"
	say "  desktop  $appdir/siphon.desktop"

	command -v update-desktop-database >/dev/null 2>&1 \
		&& run update-desktop-database "$appdir" 2>/dev/null || true
fi

# --- enable ----------------------------------------------------------------
if systemd_ok; then
	step "enabling socket activation"

	# A siphond started by hand owns its socket. Enabling the socket unit binds
	# a second one at the same path, which orphans the first -- it keeps running,
	# reachable by nobody, and holding the task list that is about to be
	# restored by its replacement. Stop it first, politely, so it pauses its
	# transfers and writes their control files on the way out.
	if pgrep -u "$(id -u)" -x siphond >/dev/null 2>&1 && \
	   ! systemctl --user is-active --quiet siphond.service; then
		say "  ${c_dim}stopping a siphond that systemd does not manage${c_off}"
		pkill -u "$(id -u)" -TERM -x siphond || true
		# It pauses every transfer and saves before exiting, which is not
		# instant on a busy machine.
		for _ in 1 2 3 4 5 6 7 8 9 10; do
			pgrep -u "$(id -u)" -x siphond >/dev/null 2>&1 || break
			sleep 1
		done
	fi

	systemctl --user daemon-reload
	# The *socket*, not the service: that is what makes the daemon start on
	# demand and stay stopped the rest of the time.
	systemctl --user enable --now siphond.socket
	say "  ${c_dim}siphond starts on the first client connection${c_off}"
elif [ "$scope" = system ] && [ -z "$destdir" ]; then
	say ""
	say "  ${c_dim}units are in $unitdir; each user enables them once:${c_off}"
	say "    ${c_bold}systemctl --user enable --now siphond.socket${c_off}"
else
	say "  ${c_dim}(systemctl skipped)${c_off}"
fi

# ------------------------------------------------------------------- epilogue

say ""
say "${c_green}installed${c_off} $("$here/bin/Release/siphon" version 2>/dev/null | head -1 || echo siphon)"

if [ -n "$destdir" ]; then
	say "  ${c_dim}staged under $destdir; nothing on this machine was changed${c_off}"
	exit 0
fi

case ":${PATH}:" in
*":$run_bindir:"*)
	say "  ${c_dim}$run_bindir is on your PATH${c_off}" ;;
*)
	warn "$run_bindir is not on your PATH; add it:"
	say "    fish:  fish_add_path $run_bindir"
	say "    bash:  echo 'export PATH=\"$run_bindir:\$PATH\"' >> ~/.bashrc" ;;
esac

say ""
say "  Check it:  ${c_bold}$run_bindir/siphon ping${c_off}"
say ""
say "  Then load the extension once:"
say "    1. open chrome://extensions"
say "    2. turn on Developer mode"
say "    3. Load unpacked -> ${c_bold}$run_sharedir/extension${c_off}"
say ""
say "  Its id must be $ext_id. A different one means the key in"
say "  manifest.json did not survive, and the native host will refuse it."

if [ "$scope" = system ]; then
	say ""
	say "  ${c_dim}System scope wrote host manifests for Chrome and Chromium only.${c_off}"
	say "  ${c_dim}Brave, Edge and Vivaldi read per-user directories; for those run${c_off}"
	say "  ${c_dim}this script again without --system as the user who browses.${c_off}"
fi

if [ "$mode" = link ]; then
	say ""
	say "  Linked, so updating the binaries is just:"
	say "    ${c_bold}cd $here && git pull && make -C build -j$jobs config=release${c_off}"
	say "  ${c_dim}The extension is a copy, so a change to it still needs this script.${c_off}"
	say "  ${c_dim}Moving or deleting this clone breaks the install.${c_off}"
fi
say "  Remove with: ${c_bold}$here/install.sh --uninstall${c_off}"
