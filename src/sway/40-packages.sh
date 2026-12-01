# 40-packages.sh
# ---------------------------------------------------------------------
# =====================================================================
#  Packages
# =====================================================================

PKGS_CORE=(
	sway foot wofi swaybg swayidle swaylock mako-notifier weston
	grim slurp wl-clipboard xwayland xdg-desktop-portal-wlr xdg-desktop-portal-gtk
	dbus dbus-x11 dbus-user-session libpam-systemd polkitd pkexec mate-polkit mate-polkit-bin brightnessctl playerctl
	# pipewire-pulse is what answers the PulseAudio protocol. Without it
	# pavucontrol sits on "establishing connection to PulseAudio" forever: the
	# client looks for a server speaking that protocol, pipewire alone does not,
	# and nothing reports an error - it simply waits.
	#
	# `pipewire` does not depend on it (not even as a Recommends that
	# --no-install-recommends would honour), so it has to be named explicitly.
	# The ALSA and JACK pieces are here for the same reason: they are separate
	# packages, and a program using either of those APIs is just as silent when
	# they are absent.
	network-manager pipewire pipewire-pulse wireplumber pulseaudio-utils
	pipewire-alsa libspa-0.2-jack
	fonts-jetbrains-mono fonts-font-awesome fonts-dejavu-core fonts-noto-color-emoji
	adwaita-icon-theme libglib2.0-bin gsettings-desktop-schemas xdg-user-dirs
	gtk2-engines-murrine gnome-themes-extra librsvg2-common libgtk-3-bin
	xz-utils curl ca-certificates jq unzip tar sudo xdg-utils
	desktop-file-utils
	# bar actions: notify-send for the helpers, cal for the clock popup
	libnotify-bin bsdmainutils
)

# libpam-systemd is only a Recommends of sddm and of systemd-sysv, so
# `apt install --no-install-recommends` silently skips it. Without pam_systemd
# there is no logind session, /run/user/<uid> is never created, and sway
# cannot open its DRM device: the greeter accepts the password, the screen
# goes black and sway has already exited. It is therefore listed explicitly,
# and so is the seat manager used when logind is not in charge.

PKGS_APPS=(
	pcmanfm gvfs gvfs-backends btop fastfetch pavucontrol network-manager-gnome
	imv nomacs mpv wlogout swappy cliphist
	imagemagick
)

# Pills on the bar call these directly; without them a click silently does
# nothing, so they are core rather than optional apps.
# PCManFM delegates archive handling to an external program (it hard-codes
# "ark" rather than using any registered handler) and removable-media eject
# goes through udisks2 + a polkit agent. Without this trio the context menu
# entries exist but do nothing.
PKGS_FILEMANAGER_DEPS=(
	# libfm does not hard-code one archiver: /usr/share/libfm/archivers.list
	# defines file-roller, xarchiver, squeeze, engrampa and ark, and any of them
	# works. xarchiver is chosen because it is the lightest of the five
	# (~1.7 MB, 4 dependencies) and is a GTK app like the rest of the rice -
	# ark would pull in ~33 KDE libraries for the same result.
	xarchiver
	7zip             # 7z support behind xarchiver
	udisks2          # mount/eject removable media
	# polkitd, pkexec and the authentication agent are not listed here: they
	# are desktop infrastructure rather than file-manager extras, so they live
	# in PKGS_CORE. Keeping them here meant a core-only install had no polkit
	# agent at all, and every GUI program that needs authorization (udisks2,
	# pkexec, gvfs) failed to raise a dialog.
	gvfs             # trash, network and mtp volumes
	gvfs-backends
	gvfs-fuse
)

PKGS_BAR_DEPS=(
	pavucontrol    # volume / microphone pill
	python3-gi     # sway-everforest-powermenu-ui (GTK3 power overlay)
	gir1.2-gtk-3.0 # GTK3 typelib for sway-everforest-powermenu-ui
	wlogout        # kept for compatibility
	wofi           # launcher pill (also in core, kept here for clarity)
	network-manager-gnome  # nm-connection-editor, right-click on the network pill
)

PKGS_ICONS_FALLBACK=(numix-icon-theme numix-icon-theme-circle)

apt_update_once() {
	if ((APT_UPDATED)); then return 0; fi
	ui_step "refreshing package lists (apt-get update)"
	if ! apt-get update -qq >>"${LOG_FILE}" 2>&1; then
		ui_warn "apt-get update reported an error - continuing with the existing lists"
	fi
	APT_UPDATED=1
}
APT_UPDATED=0

apt_install() {
	# apt_install <group-label> <pkg>...
	local label="$1"; shift
	if [[ ${OPT_DRY_RUN} -eq 1 ]]; then
		local -a missing=()
		local q
		for q in "$@"; do
			[[ -n "${q}" ]] || continue
			pkg_installed "${q}" || missing+=("${q}")
		done
		if [[ ${#missing[@]} -gt 0 ]]; then
			ui_dim "would install ${label}: ${missing[*]}"
		else
			ui_ok "${label}: already installed"
		fi
		return 0
	fi
	local -a want=() need=()
	local p
	for p in "$@"; do
		[[ -z "${p}" ]] && continue
		want+=("${p}")
		pkg_installed "$p" || need+=("${p}")
	done
	# Record every package this script is responsible for, including ones that
	# happened to be installed already: the uninstall step compares the list
	# against preinstalled-packages.txt and only removes what was genuinely
	# absent before. Skipping the recording here is why a re-run on a machine
	# that already had the packages left nothing to uninstall.
	local rec
	for rec in "${want[@]}"; do manifest_pkg "$(apt_cleanup_name "${rec}")"; done

	if [[ ${#need[@]} -eq 0 ]]; then
		ui_ok "${label}: already installed (${#want[@]} packages)"
		return 0
	fi
	ui_step "${label}: installing ${#need[@]} package(s)"
	ui_dim "  ${need[*]}"
	apt_update_once
	if ! apt-get install -y --no-install-recommends -o Dpkg::Options::=--force-confdef \
		-o Dpkg::Options::=--force-confold "${need[@]}" >>"${LOG_FILE}" 2>&1; then
		# A version conflict with a leftover sid runtime is recoverable: widen
		# the pin for exactly those packages and try once more. Anything else
		# (a genuinely missing package, no network) keeps the plain failure.
		if apt_rescue_version_conflict "${LOG_FILE}" "${need[@]}"; then
			ui_dim "  retrying with the widened pin"
			if apt-get install -y --no-install-recommends -o Dpkg::Options::=--force-confdef \
				-o Dpkg::Options::=--force-confold "${need[@]}" >>"${LOG_FILE}" 2>&1; then
				ui_ok "${label}: done"
				return 0
			fi
		fi
		ui_err "apt could not install: ${need[*]}"
		ui_dim "  see ${LOG_FILE}"
		return 1
	fi
	ui_ok "${label}: done"
}

install_packages() {
	ui_hdr "Packages"
	if [[ ${CORE} -eq 1 ]]; then
		apt_install "core" "${PKGS_CORE[@]}" || die "the core package set is required; aborting"
	fi
	if [[ ${APPS} -eq 1 ]]; then
		# The file manager's extract and eject menu entries need these.
		apt_install "file manager" "${PKGS_FILEMANAGER_DEPS[@]}" || \
			ui_warn "archive and removable-media actions may not work"
		# libfm picks the first entry in archivers.list that is installed, so a
		# pre-existing file-roller/engrampa is fine too. Only warn when nothing
		# can handle an archive at all.
		local archiver_ok=0 a
		for a in file-roller xarchiver engrampa ark squeeze; do
			if command -v "${a}" >/dev/null 2>&1; then archiver_ok=1; break; fi
		done
		if [[ ${archiver_ok} -eq 0 ]]; then
			ui_warn "no archive manager found - extracting from the file manager will not work"
		fi
	fi
	if [[ ${DOTS} -eq 1 ]]; then
		# The bar's pills call these; without them a click does nothing.
		apt_install "bar actions" "${PKGS_BAR_DEPS[@]}" || \
			ui_warn "some bar actions will not work (their programs are missing)"
	fi
	if [[ ${APPS} -eq 1 ]]; then
		apt_install "apps" "${PKGS_APPS[@]}" || ui_warn "some optional apps failed to install (the rice still works)"
	fi
	if [[ ${ICONS} -eq 1 && ${ICON_EMBEDDED:-0} -eq 0 ]]; then
		apt_install "icon fallback" "${PKGS_ICONS_FALLBACK[@]}" || true
	fi
	if [[ ${GTK_THEME} -eq 1 ]]; then
		apt_install "gtk theme deps" gtk2-engines-murrine gnome-themes-extra librsvg2-common libgtk-3-bin || true
	fi
}

# ---------------------------------------------------------------------
#  swayfx: the blur fork of sway
# ---------------------------------------------------------------------
#  The rice's configuration is written for swayfx, not for stock sway: blur,
#  blur_xray, blur_radius, layer_effects and `for_window ... blur on` are all
#  swayfx extensions. Stock sway does not know them, and its response is a red
#  swaynag banner reading "Unknown command" on every start - which is exactly
#  what a fresh Debian install produced before this function existed.
#
#  Debian has no swayfx package, so it is built from source here. The build is
#  the reason PKGS_SWAYFX_BUILD exists: meson, ninja, a compiler and the
#  wlroots/scenefx headers.
#
#  Version pinning matters. swayfx tracks a specific wlroots, and the system
#  wlroots in trixie is too old for it, so the sid wlroots is pulled in through
#  a pinned apt source - see the note in install_packages().
SWAYFX_VERSION="${SWAYFX_VERSION:-0.6}"
SWAYFX_URL="https://codeload.github.com/WillPower3309/swayfx/tar.gz/refs/tags/${SWAYFX_VERSION}"

# ---------------------------------------------------------------------
#  sid apt source for the wlroots/scenefx that swayfx needs
# ---------------------------------------------------------------------
#  swayfx 0.6 targets wlroots 0.20 and scenefx 0.5. Debian 13 (trixie) ships
#  wlroots 0.18 and no scenefx at all, so the build cannot be satisfied from the
#  stable suite. The two development packages are pulled from sid, and nothing
#  else is: a blanket sid source would let an unrelated `apt upgrade` drag the
#  whole system off stable.
#
#  A pin file keeps that promise. Packages matching libwlroots-0.20* and
#  scenefx* prefer sid (990), everything else prefers trixie (900) and sid sits
#  at 100 - the standard "sid is available but almost never chosen" setup.
# ---------------------------------------------------------------------
#  Rescue: a -dev package that cannot be installed because a newer runtime is
#  already present
# ---------------------------------------------------------------------
#  A machine that once had the sid source enabled can keep the runtime libraries
#  from it after the source is removed - libwayland 1.26 and libpango 1.58 are
#  common leftovers. The matching -dev packages then come from trixie, where
#  they still point at 1.23 and 1.56, and apt refuses the transaction:
#
#    libwayland-dev : Depends libwayland-cursor0 (= 1.23.1-3)
#                     but 1.26.0-1 is to be installed
#
#  apt_install has no way out of that on its own: the pin that would let the
#  newer -dev packages through is not there any more. This detects the shape of
#  the failure and re-adds a narrow sid pin so the matching versions can come
#  in.
#
#  Only the packages named in the error are widened, not the whole archive, and
#  the usual priorities stay in place for everything else.
apt_rescue_version_conflict() {
	local log="$1"
	shift
	local -a want=("$@")

	# The signature of a version conflict, as opposed to a network failure or a
	# missing package name.
	grep -qE "but .* is to be installed|is not going to be installed|held broken packages" \
		"${log}" 2>/dev/null || return 1

	ui_dim "  apt reports a version conflict; widening the sid pin for these packages"

	# What the error names as already-present-but-too-new.
	local -a pinned=()
	local pkg
	for pkg in $(grep -oE "Depends: [a-z0-9.+-]+" "${log}" 2>/dev/null |
		awk '{print $2}' | sort -u); do
		pinned+=("${pkg}")
	done
	for pkg in "${want[@]}"; do pinned+=("$(apt_cleanup_name "${pkg}")"); done
	[[ ${#pinned[@]} -eq 0 ]] && return 1

	if [[ ! -f "${SID_SOURCE}" ]]; then
		cat >"${SID_SOURCE}" <<'EOF'
# Added by the Sway Everforest installer (version-conflict rescue).
deb http://deb.debian.org/debian sid main
EOF
		register_file "${SID_SOURCE}"
		SID_SOURCE_ADDED=1
	fi

	# Rewrite the pin so the rescued packages and their -dev counterparts prefer
	# sid. Everything else keeps the normal 900/100 split.
	{
		printf 'Package: *\nPin: release a=stable\nPin-Priority: 900\n\n'
		printf 'Package: *\nPin: release a=unstable\nPin-Priority: 100\n\n'
		# Naming a package that does not exist is harmless to apt but makes the
		# pin confusing to read, so both halves are only added when the name
		# actually exists in some configured suite.
		local list=""
		local add
		for pkg in "${pinned[@]}"; do
			[[ -n "${pkg}" ]] || continue
			for add in "${pkg}" "${pkg%-dev}-dev" "${pkg}-dev"; do
				# Collapse to one of the two real shapes.
				case "${add}" in
				*-dev-dev) continue ;;
				esac
				apt-cache show "${add}" >/dev/null 2>&1 || continue
				case " ${list} " in
				*" ${add} "*) continue ;;
				esac
				list="${list}${list:+ }${add}"
			done
		done
		[[ -z "${list}" ]] && return 1
		printf 'Package: %s\nPin: release a=unstable\nPin-Priority: 990\n' "${list}"
	} >"${SID_PIN}" 2>/dev/null || return 1
	register_file "${SID_PIN}"

	APT_UPDATED=0
	apt_update_once
	return 0
}

SID_SOURCE="/etc/apt/sources.list.d/everforest-sid.list"
SID_PIN="/etc/apt/preferences.d/everforest-sid.pin"

# Track whether this run created the temporary sid source/pin files. They are
# ALWAYS removed as soon as swayfx finishes building (and by cleanup() on any
# early exit) so a subsequent `apt upgrade` can never pull sid packages.
SID_SOURCE_ADDED="${SID_SOURCE_ADDED:-0}"
SID_PIN_ADDED="${SID_PIN_ADDED:-0}"
SWAYFX_INSTALLED="${SWAYFX_INSTALLED:-0}"

sid_source_remove() {
	local removed=0
	if [[ ${SID_SOURCE_ADDED:-0} -eq 1 && -f "${SID_SOURCE}" ]]; then
		rm -f "${SID_SOURCE}" 2>/dev/null || true
		removed=1
	elif [[ -f "${SID_SOURCE}" ]] && grep -q '^# Added by the Sway Everforest installer\.' "${SID_SOURCE}" 2>/dev/null; then
		rm -f "${SID_SOURCE}" 2>/dev/null || true
		removed=1
	fi
	if [[ ${SID_PIN_ADDED:-0} -eq 1 && -f "${SID_PIN}" ]]; then
		rm -f "${SID_PIN}" 2>/dev/null || true
		removed=1
	elif [[ -f "${SID_PIN}" ]] && grep -q '^# Added by the Sway Everforest installer\.' "${SID_PIN}" 2>/dev/null; then
		rm -f "${SID_PIN}" 2>/dev/null || true
		removed=1
	fi
	SID_SOURCE_ADDED=0
	SID_PIN_ADDED=0

	if [[ ${removed} -eq 1 ]]; then
		ui_dim "  removed temporary sid apt source and pin"
		APT_UPDATED=0
		if command -v timeout >/dev/null 2>&1; then
			timeout 120 apt-get update -qq >>"${LOG_FILE}" 2>&1 || true
		else
			apt-get update -qq >>"${LOG_FILE}" 2>&1 || true
		fi
	fi
	return 0
}

sid_source_ensure() {
	if [[ ${OPT_DRY_RUN} -eq 1 ]]; then
		ui_dim "would add a temporary pinned sid source for the wlroots/scenefx headers"
		return 0
	fi

	# Already satisfiable? Then the source is not needed at all.
	if pkg-config --exists wlroots-0.20 scenefx-0.5 2>/dev/null; then
		return 0
	fi

	ui_step "adding a temporary pinned sid source for the swayfx build headers"

	if [[ ! -f "${SID_SOURCE}" ]]; then
		# https, not http: the mirrors time out over plain http on some
		# networks and apt then hangs rather than failing fast.
		cat >"${SID_SOURCE}" <<'EOF'
# Added by the Sway Everforest installer.
#
# Temporary source used only while building swayfx; removed automatically once
# the build completes.
deb https://deb.debian.org/debian sid main
EOF
		SID_SOURCE_ADDED=1
	fi

	if [[ ! -f "${SID_PIN}" ]]; then
		cat >"${SID_PIN}" <<'EOF'
# Added by the Sway Everforest installer.
#
# Temporary pin used only while building swayfx; removed automatically once
# the build completes.
Package: *
Pin: release a=stable
Pin-Priority: 900

Package: *
Pin: release n=trixie
Pin-Priority: 900

Package: *
Pin: release a=unstable
Pin-Priority: 100

Package: libwlroots-0.20* scenefx* libscenefx*
Pin: release a=unstable
Pin-Priority: 990
EOF
		SID_PIN_ADDED=1
	fi

	# Force a refresh even if apt-get update already ran earlier in this
	# install.
	#
	# APT_UPDATED exists so the package steps do not refresh the lists over and
	# over, but the earlier refresh happened before this source file existed -
	# so the sid index was never fetched and the two -dev packages below were
	# "unable to locate". Clearing the flag is what makes the next call actually
	# run apt-get update again.
	APT_UPDATED=0
	apt_update_once

	# Prove the packages are reachable before the build tries to install them.
	# Without this the failure surfaced much later as a wall of "Unable to
	# locate package" lines from apt, which reads like a broken installer
	# rather than "the sid mirror could not be reached".
	if ! apt-cache show libwlroots-0.20-dev >/dev/null 2>&1; then
		ui_err "libwlroots-0.20-dev is still not visible after adding the sid source"
		ui_dim "  the source is ${SID_SOURCE}; check that the sid mirror is reachable"
		return 1
	fi
	if ! apt-cache show libscenefx-0.5-dev >/dev/null 2>&1; then
		ui_err "libscenefx-0.5-dev is still not visible after adding the sid source"
		ui_dim "  the source is ${SID_SOURCE}; check that the sid mirror is reachable"
		return 1
	fi

	return 0
}

# Install the swayfx build dependencies without recording them for uninstall.
#
# These are needed for the compile and nothing else: meson, ninja, a compiler
# and a pile of -dev headers. Recording them in the manifest would make
# --uninstall try to remove them much later, when they have already been
# dropped on purpose. They are therefore installed here, outside apt_install(),
# and removed again as soon as the build finishes.
swayfx_build_deps_install() {
	local -a deps=(
		meson ninja-build gcc pkg-config curl xz-utils
		libwlroots-0.20-dev libscenefx-0.5-dev
		libwayland-dev wayland-protocols
		libpcre2-dev libjson-c-dev libevdev-dev libinput-dev
		libxkbcommon-dev libcairo2-dev libpango1.0-dev
		libgdk-pixbuf-2.0-dev libpam0g-dev libcap-dev
		libsystemd-dev libdisplay-info-dev libliftoff-dev
		libdrm-dev libgbm-dev libegl-dev libgles-dev
	)

	# Only what is actually missing, so a machine that already has a compiler
	# does not get it removed afterwards.
	local -a need=() p
	for p in "${deps[@]}"; do
		pkg_installed "${p}" || need+=("${p}")
	done

	if [[ ${#need[@]} -eq 0 ]]; then
		SWAYFX_DEPS_ADDED=()
		return 0
	fi

	# This is the slow step, not the compile: pulling the Qt-free but still
	# sizeable -dev set plus the sid copies of wlroots and scenefx takes a
	# minute or two on a warm cache and considerably longer on a cold one.
	# Saying so up front stops it looking like the installer has hung, which is
	# what "compiling (this takes a few minutes)" used to imply when the actual
	# compile is the fast part.
	ui_dim "  installing ${#need[@]} build package(s) - this is the slowest step"
	apt_update_once
	if ! apt-get install -y --no-install-recommends -o Dpkg::Options::=--force-confdef \
		-o Dpkg::Options::=--force-confold "${need[@]}" >>"${LOG_FILE}" 2>&1; then
		ui_err "the swayfx build dependencies could not be installed"
		return 1
	fi

	# Remember exactly what this run added, so the cleanup removes only that.
	SWAYFX_DEPS_ADDED=("${need[@]}")
	return 0
}

# Remove the build-only packages again.
#
# apt-get remove, not purge: the configuration files of a -dev package are
# tiny and purging risks taking a runtime library another program still wants.
# The removal is best-effort - a package that something else now depends on is
# simply kept, which is what apt decides on its own.
swayfx_build_deps_remove() {
	[[ ${#SWAYFX_DEPS_ADDED[@]} -eq 0 ]] && return 0

	# The two runtime libraries stay. libwlroots-0.20 and libscenefx-0.5 are
	# linked by the swayfx binary itself:
	#
	#   libscenefx-0.5.so => /usr/lib/x86_64-linux-gnu/libscenefx-0.5.so
	#
	# apt marks them automatic because only a -dev package depends on them, so
	# `apt-get remove --autoremove` on the -dev packages takes the runtime
	# libraries with it. sway then fails to resolve its own shared objects,
	# exits immediately, and SDDM drops straight back to the login screen - a
	# black flash and no session, with nothing obvious in the logs.
	#
	# Marking them manual first is what keeps autoremove away from them. This is
	# the whole reason the removal below lists packages one by one instead of
	# passing everything and letting apt decide.
	local p
	for p in libwlroots-0.20-0 libwlroots-0.20 libscenefx-0.5; do
		if dpkg-query -W -f='${Status}' "${p}" 2>/dev/null | grep -q "ok installed"; then
			apt-mark manual "${p}" >>"${LOG_FILE}" 2>&1 || true
		fi
	done

	# Build-only packages, removed explicitly. --autoremove is deliberately NOT
	# used: with the runtime libraries protected above it would be harmless, but
	# the flag is what caused the black screen in the first place, and an
	# explicit list is easier to reason about.
	local -a removable=()
	for p in "${SWAYFX_DEPS_ADDED[@]}"; do
		case "${p}" in
		# Runtime libraries and anything that could pull them out.
		libwlroots-0.20|libscenefx-0.5) continue ;;
		esac
		removable+=("${p}")
	done

	if [[ ${#removable[@]} -gt 0 ]]; then
		ui_dim "  removing ${#removable[@]} build-only package(s)"
		# A timeout because this also runs from the EXIT trap: if apt is holding
		# a lock, waiting on a dead mirror or asking a question, the script would
		# otherwise hang on the way out and the user would see a frozen terminal
		# with no explanation. A skipped cleanup is recoverable, a hung exit is
		# not.
		if command -v timeout >/dev/null 2>&1; then
			timeout 180 apt-get remove -y "${removable[@]}" >>"${LOG_FILE}" 2>&1 || true
		else
			apt-get remove -y "${removable[@]}" >>"${LOG_FILE}" 2>&1 || true
		fi
	fi

	SWAYFX_DEPS_ADDED=()
	return 0
}

# Is the running compositor already swayfx?
swayfx_present() {
	local v
	v="$(sway --version 2>/dev/null | head -1)"
	case "${v}" in
	*swayfx*) return 0 ;;
	esac
	return 1
}

# Build and install swayfx, replacing the distro sway binary.
#
# The distro package stays installed: it owns /usr/share/sway and the man
# pages, and swayfx only overwrites /usr/bin/sway. That keeps `apt remove sway`
# meaningful and means a failed build leaves a working (if blur-less) system.
swayfx_install() {
	if swayfx_present; then
		ui_dim "swayfx already installed ($(sway --version 2>/dev/null | head -1))"
		# Clean up any leftover everforest-sid source from an earlier install.
		[[ ${OPT_DRY_RUN} -eq 1 ]] || sid_source_remove
		return 0
	fi

	if [[ ${OPT_DRY_RUN} -eq 1 ]]; then
		ui_dim "would build swayfx ${SWAYFX_VERSION} from source and install it over /usr/bin/sway"
		return 0
	fi

	ui_step "Building swayfx ${SWAYFX_VERSION} (the blur fork of sway)"

	# The headers come from sid; see sid_source_ensure().
	sid_source_ensure || return 1

	# Build deps, installed outside the manifest: they are removed again at the
	# end of this function. libwlroots-0.20-dev and libscenefx-0.5-dev come from
	# sid; trixie ships versions swayfx cannot compile against.
	SWAYFX_DEPS_ADDED=()
	if ! pkg-config --exists wlroots-0.20 scenefx-0.5 2>/dev/null; then
		ui_step "installing the swayfx build dependencies"
		swayfx_build_deps_install || return 1
	fi

	local work="${TMPWORK}/swayfx"
	rm -rf "${work}"
	mkdir -p "${work}"

	ui_dim "downloading swayfx ${SWAYFX_VERSION}"
	if ! curl -sSL --compressed -o "${work}/swayfx.tar.gz" "${SWAYFX_URL}"; then
		ui_err "could not download ${SWAYFX_URL}"
		return 1
	fi
	if ! tar -xzf "${work}/swayfx.tar.gz" -C "${work}" 2>/dev/null; then
		ui_err "the swayfx tarball is damaged"
		return 1
	fi

	local src
	src="$(find "${work}" -maxdepth 1 -type d -name 'swayfx-*' | head -1)"
	if [[ -z "${src}" ]]; then
		ui_err "the swayfx source tree is missing"
		return 1
	fi

	# Build a release binary, not meson's default debug one.
	#
	# Without --buildtype the compile uses optimisation=0 and keeps all debug
	# symbols: measured on this machine that produces a 6.0 MB compositor
	# instead of a 0.8 MB one, and the compositor is the single hottest process
	# on the desktop. The build itself takes ~10s longer at -O2, which is a one
	# time cost paid during install and repaid on every frame afterwards.
	#
	# b_ndebug=true drops the assert() calls, which is what upstream ships.
	ui_dim "configuring (release build)"
	if ! (cd "${src}" && meson setup build -Dprefix=/usr -Dwerror=false \
		--buildtype=release -Db_ndebug=true) >>"${LOG_FILE}" 2>&1; then
		ui_err "meson setup failed for swayfx (see ${LOG_FILE})"
		return 1
	fi

	# Compile in parallel, explicitly.
	#
	# ninja already defaults to nproc+2 jobs, so the cores were not being left
	# idle - but the message said "a few minutes" while the compile takes about
	# twenty seconds on a four-core machine, which made a healthy build look
	# stuck. Saying the job count and the real order of magnitude keeps the
	# progress honest, and -j is passed so the parallelism does not depend on
	# ninja's default changing between versions.
	local jobs
	jobs="$(nproc 2>/dev/null || echo 2)"
	ui_dim "compiling with ${jobs} parallel job(s) (about 30 seconds on a modern CPU, longer on older hardware)"
	if ! (cd "${src}" && ninja -C build -j "${jobs}") >>"${LOG_FILE}" 2>&1; then
		ui_err "the swayfx build failed (see ${LOG_FILE})"
		return 1
	fi

	# No backup of the distro binary is kept: --uninstall removes swayfx
	# outright rather than reverting to stock sway, so there would be nothing to
	# restore it for. Reinstalling the sway package brings the distro binary
	# back if it is ever wanted.
	# Strip the symbol table before installing.
	#
	# b_ndebug only removes asserts; the symbol names a release build still
	# carries cost about 15% of the file (0.76 MB -> 0.65 MB measured) and are
	# of no use to anyone who is not running a debugger against the package.
	# The failure is not fatal: an unstripped binary works exactly the same.
	local bin="${src}/build/sway/sway"
	if command -v strip >/dev/null 2>&1; then
		strip --strip-unneeded "${bin}" 2>/dev/null || true
	fi

	if ! install -m 755 "${bin}" /usr/bin/sway; then
		ui_err "could not install the swayfx binary"
		return 1
	fi
	register_file /usr/bin/sway

	# swaymsg/swaynag/swaybar come from the same build and must match the
	# compositor's IPC; the distro ones are usually compatible, but shipping the
	# matching set removes a class of "version mismatch" surprises.
	for b in swaymsg swaynag swaybar; do
		if [[ -x "${src}/build/${b}/${b}" ]]; then
			install -m 755 "${src}/build/${b}/${b}" "/usr/bin/${b}" 2>/dev/null || true
		fi
	done

	# The distro package is held so an apt upgrade cannot quietly replace
	# swayfx with stock sway again - that would bring the red banner back.
	apt-mark hold sway >>"${LOG_FILE}" 2>&1 || true

	# The compiler and headers have done their job; drop them so the machine is
	# not left with a toolchain it never asked for, then remove the temporary
	# sid apt source and refresh package lists so `apt upgrade` stays on stable.
	swayfx_build_deps_remove
	sid_source_remove

	SWAYFX_INSTALLED=1
	ui_ok "swayfx ${SWAYFX_VERSION} installed over /usr/bin/sway"
	return 0
}

# ---------------------------------------------------------------------
#  Optional software (third page of the TUI)
# ---------------------------------------------------------------------
install_optional_software() {
	local any=0
	[[ ${SOFT_ZENNB:-0} -eq 1 || ${SOFT_VLC:-0} -eq 1 || ${SOFT_OBS:-0} -eq 1 || ${SOFT_FCITX:-0} -eq 1 || ${SOFT_OSK:-0} -eq 1 ]] && any=1
	[[ ${any} -eq 1 ]] || return 0

	ui_hdr "Optional software"

	if [[ ${SOFT_VLC:-0} -eq 1 ]]; then
		apt_install "vlc" vlc || ui_warn "VLC could not be installed"
	fi
	if [[ ${SOFT_OBS:-0} -eq 1 ]]; then
		apt_install "obs-studio" obs-studio || ui_warn "OBS could not be installed"
	fi
	if [[ ${SOFT_FCITX:-0} -eq 1 ]]; then
		# Chinese pinyin plus the input-method modules GTK and Qt need.
		apt_install "fcitx5" fcitx5 fcitx5-chinese-addons \
			fcitx5-frontend-gtk3 fcitx5-frontend-gtk4 \
			fcitx5-frontend-qt6 fcitx5-config-qt \
			|| ui_warn "fcitx5 could not be installed"
		if [[ ${OPT_DRY_RUN} -eq 0 ]]; then
			write_fcitx_env
		fi
	fi
	if [[ ${SOFT_ZENNB:-0} -eq 1 ]]; then
		install_zen_browser || ui_warn "Zen Browser could not be installed"
	fi
	if [[ ${SOFT_OSK:-0} -eq 1 ]]; then
		# Accessibility on-screen keyboard. wvkbd is the only one worth
		# installing here: 800 KB, a single package, and it links nothing but
		# libwayland-client plus cairo/pango which the bar already needs.
		# squeekboard pulls 4 packages and 26 MB, onboard pulls 119 and
		# maliit-keyboard 105 MB - all of them far heavier for the same job.
		apt_install "wvkbd" wvkbd || ui_warn "wvkbd could not be installed"
	fi
	return 0
}

# GTK/Qt applications only pick fcitx5 up when the IM module is exported.
write_fcitx_env() {
	local dir="${HOME_DIR}/.config/environment.d"
	local fdir="${HOME_DIR}/.config/fcitx5"
	if [[ ${OPT_DRY_RUN} -eq 1 ]]; then
		ui_dim "would configure fcitx5 (im-config, layout order, Ctrl+Space)"
		return 0
	fi

	# 1) Tell the session to use fcitx5. im-config writes ~/.xinputrc, which is
	#    what GTK/Qt and the X11 bridge read on login.
	if command -v im-config >/dev/null 2>&1; then
		as_user im-config -n fcitx5 >/dev/null 2>&1 ||
			ui_warn "im-config could not be set to fcitx5"
	fi

	# 2) Export the IM modules so every toolkit picks fcitx up.
	mkdir -p "${dir}"
	cat >"${dir}/fcitx5.conf" <<'ENVFILE'
GTK_IM_MODULE=fcitx
QT_IM_MODULE=fcitx
XMODIFIERS=@im=fcitx
SDL_IM_MODULE=fcitx
GLFW_IM_MODULE=ibus
ENVFILE
	register_file "${dir}/fcitx5.conf"
	chown_user "${dir}" 2>/dev/null || true

	# 3) Input method order: English first, Pinyin second. The file must be
	#    self-contained - fcitx5 appends its own [Groups] block on first run, and
	#    a duplicate section means the older one wins.
	mkdir -p "${fdir}"
	cat >"${fdir}/profile" <<'FCPROFILE'
[Groups/0]
Name=Default
Default Layout=us
DefaultIM=keyboard-us

[Groups/0/Items/0]
Name=keyboard-us
Layout=

[Groups/0/Items/1]
Name=pinyin
Layout=

[GroupOrder]
0=Default
FCPROFILE
	register_file "${fdir}/profile"
	chown_user "${fdir}" 2>/dev/null || true

	# 4) Ctrl+Space is bound in the sway config, NOT here.
	#
	# fcitx5's TriggerKeys only works on X11, where the client can grab the
	# keyboard globally. Under Wayland no client sees keys it does not own, so
	# a TriggerKeys entry here would be dead weight - and worse, on the X11
	# bridge it would race the compositor binding for the same combination.
	# Keeping the key list empty leaves sway as the single owner.
	cat >"${fdir}/config" <<'FCCONFIG'
[Hotkey]
TriggerKeys=
EnumerateWithTriggerKeys=True
FCCONFIG
	register_file "${fdir}/config"
	chown_user "${fdir}" 2>/dev/null || true

	# fcitx5 keeps the key bindings in a *second* file, conf/hotkey.conf, and
	# reads that one at runtime. Clearing TriggerKeys only in config left the
	# conflict in place, so both have to agree: empty here too, or fcitx5 grabs
	# Ctrl+Space again and the compositor binding never fires.
	mkdir -p "${fdir}/conf"
	cat >"${fdir}/conf/hotkey.conf" <<'FCHOTKEY'
[Hotkey]
EnumerateWithTriggerKeys=True
EnumerateForwardKeys=
EnumerateBackwardKeys=

# Ctrl+Space is handled by the compositor (see the sway config), because a
# Wayland client cannot grab keys globally. Leaving this list empty keeps
# fcitx5 from competing for the same combination.
[Hotkey/TriggerKeys]
FCHOTKEY
	register_file "${fdir}/conf/hotkey.conf"
	chown_user "${fdir}" 2>/dev/null || true

	ui_ok "fcitx5 enabled (English + Pinyin, Ctrl+Space via sway)"
	return 0
}

# Zen Browser ships as an official Linux tarball on GitHub Releases.
#
# Installing directly from the official release archive (the same URL used by
# https://updates.zen-browser.app/install.sh) into the exact same layout
# (~/.tarball-installations/zen, ~/.local/bin/zen, ~/.local/share/applications/zen.desktop)
# avoids several failure modes in the upstream shell wrapper:
#   - `mkdir` without `-p` failing on fresh accounts;
#   - `curl -L` without `--fail` / `--retry` silently downloading HTML error pages;
#   - extracting ~460 MB inside `/tmp` (which overflows small tmpfs partitions);
#   - leaking `/tmp/zen.*` temp files on error;
#   - `Permission denied` when ~/.local was previously created as root.
install_zen_browser() {
	if [[ ${OPT_DRY_RUN} -eq 1 ]]; then
		ui_dim "would download and install Zen Browser into ${HOME_DIR}/.tarball-installations/zen"
		return 0
	fi

	local raw_arch zen_arch
	raw_arch="$(uname -m)"
	case "${raw_arch}" in
	x86_64)        zen_arch="x86_64" ;;
	aarch64|arm64) zen_arch="aarch64" ;;
	*)
		ui_warn "Zen Browser does not ship builds for architecture '${raw_arch}'"
		return 1
		;;
	esac

	# Ensure extraction tools exist even if --no-core was used.
	local -a need_tools=()
	have curl || need_tools+=(curl ca-certificates)
	have tar  || need_tools+=(tar)
	have xz   || need_tools+=(xz-utils)
	if [[ ${#need_tools[@]} -gt 0 ]]; then
		apt_install "zen deps" "${need_tools[@]}" || {
			ui_warn "could not install curl/tar/xz required for Zen Browser"
			return 1
		}
	fi

	# Ensure every parent directory under $HOME is owned by TARGET_USER so
	# as_user operations never hit Permission denied.
	local base_dir="${HOME_DIR}/.tarball-installations"
	local app_dir="${base_dir}/zen"
	local bin_dir="${HOME_DIR}/.local/bin"
	local apps_dir="${HOME_DIR}/.local/share/applications"
	local d
	for d in \
		"${HOME_DIR}/.local" \
		"${bin_dir}" \
		"${HOME_DIR}/.local/share" \
		"${apps_dir}" \
		"${base_dir}"; do
		if [[ ! -d "${d}" ]]; then
			install -d -o "${TARGET_USER}" -g "${TARGET_GROUP}" -m 755 "${d}"
		elif [[ "$(stat -c '%u' "${d}" 2>/dev/null || echo '')" == "0" ]]; then
			chown "${TARGET_USER}:${TARGET_GROUP}" "${d}"
		fi
	done

	local url="${ZEN_TARBALL_URL:-https://github.com/zen-browser/desktop/releases/latest/download/zen.linux-${zen_arch}.tar.xz}"
	local stage="${base_dir}/.zen-stage.$$"
	local tarball="${stage}/zen.tar.xz"
	local errlog="${TMPWORK}/zen-install.log"
	: >"${errlog}"

	ui_step "installing Zen Browser (${zen_arch})"
	rm -rf "${stage}"
	install -d -o "${TARGET_USER}" -g "${TARGET_GROUP}" -m 755 "${stage}"

	ui_dim "  downloading ${url}"
	if ! curl -fSL --retry 3 --retry-delay 3 --connect-timeout 30 \
		-o "${tarball}" "${url}" >>"${errlog}" 2>&1; then
		cat "${errlog}" >>"${LOG_FILE}" 2>/dev/null || true
		ui_warn "could not download Zen Browser"
		tail -n 8 "${errlog}" 2>/dev/null | sed 's/^/      /' >&2 || true
		rm -rf "${stage}"
		return 1
	fi
	if [[ ! -s "${tarball}" ]]; then
		ui_warn "the downloaded Zen Browser archive is empty"
		rm -rf "${stage}"
		return 1
	fi

	# Extract inside $HOME/.tarball-installations (same filesystem as target)
	# rather than /tmp so small tmpfs /tmp mounts never run out of space.
	ui_dim "  extracting archive"
	if ! tar -xJf "${tarball}" -C "${stage}" >>"${errlog}" 2>&1; then
		cat "${errlog}" >>"${LOG_FILE}" 2>/dev/null || true
		ui_warn "could not extract Zen Browser archive (corrupt download or missing xz)"
		tail -n 8 "${errlog}" 2>/dev/null | sed 's/^/      /' >&2 || true
		rm -rf "${stage}"
		return 1
	fi
	rm -f "${tarball}"

	if [[ ! -x "${stage}/zen/zen" ]]; then
		ui_warn "unexpected Zen Browser archive layout (missing zen/zen binary)"
		rm -rf "${stage}"
		return 1
	fi

	# Atomically swap into place on the same filesystem.
	rm -rf "${app_dir}"
	if ! mv "${stage}/zen" "${app_dir}"; then
		ui_warn "could not move Zen Browser into ${app_dir}"
		rm -rf "${stage}"
		return 1
	fi
	rm -rf "${stage}"
	chown_user "${app_dir}"
	manifest_dir "${app_dir}"

	local launcher="${bin_dir}/zen"
	cat >"${launcher}" <<EOF
#!/bin/bash
exec "${app_dir}/zen" "\$@"
EOF
	chmod 755 "${launcher}"
	chown_user "${launcher}"
	register_file "${launcher}"

	local icon="${app_dir}/browser/chrome/icons/default/default128.png"
	if [[ ! -f "${icon}" ]]; then
		icon="$(find "${app_dir}" -name 'default128.png' -print -quit 2>/dev/null || true)"
	fi

	# Single plain desktop entry with no Actions= sub-menu so wofi displays
	# one icon instead of a nested action list.
	local desk="${apps_dir}/zen.desktop"
	cat >"${desk}" <<EOF
[Desktop Entry]
Name=Zen Browser
Comment=Experience tranquillity while browsing the web without people tracking you!
Keywords=web;browser;internet
Exec=${app_dir}/zen %u
Icon=${icon:-zen}
Terminal=false
StartupNotify=true
StartupWMClass=zen
NoDisplay=false
Type=Application
MimeType=text/html;text/xml;application/xhtml+xml;application/vnd.mozilla.xul+xml;text/mml;x-scheme-handler/http;x-scheme-handler/https;
Categories=Network;WebBrowser;
EOF
	chmod 644 "${desk}"
	chown_user "${desk}"
	register_file "${desk}"

	if command -v update-desktop-database >/dev/null 2>&1; then
		as_user update-desktop-database "${apps_dir}" >/dev/null 2>&1 ||
			update-desktop-database "${apps_dir}" >/dev/null 2>&1 || true
	fi

	ui_ok "Zen Browser installed (${app_dir})"
	return 0
}

# ---------------------------------------------------------------------
