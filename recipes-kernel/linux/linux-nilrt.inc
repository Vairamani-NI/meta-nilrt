inherit kernel
require recipes-kernel/linux/linux-yocto.inc

KBRANCH = "nilrt/${NI_RELEASE_VERSION}/${LINUX_VERSION}"
GIT_KERNEL_REPO = "linux.git"

machine_srcrev = "${SRCREV}"

# Subfolder of the same name will be added to FILESEXTRAPATHS and also
# used for nilrt-specific config fragment manipulation during build.
# Provide a unique name for each recipe saved in the same source folder
KBUILD_FRAGMENTS_LOCATION ?= "nilrt"

LINUX_VERSION_EXTENSION = "$([ "${LINUX_KERNEL_TYPE}" != "standard" ] && echo '-${LINUX_KERNEL_TYPE}')"

# Kbuild intentionally clobbers CFLAGS/LDFLAGS for some binaries we ship in nilrt,
# particularly in the tools/ dir (fixdep, genksyms etc), and OE has this insanity check
# to see if binaries were built using the OE-supplied *FLAGS, so skip this sanity check to
# avoid this OE<>Kernel clash (linux-yocto recipe doesn't have this problem because it does
# not ship tools like we do for our 'on target versioning')
INSANE_SKIP += "ldflags"

# The default -hf arm tools don't default to -mfloat-abi=hard, and this
# causes build failures when building the scripts utilities
TOOLCHAIN_OPTIONS:append = " ${@bb.utils.contains('TUNE_FEATURES','callconvention-hard',' -mfloat-abi=hard ','',d)} ${CFLAGS} "

# No need to do debug symbol handling for kernel builds; also the default behavior
# incorrectly splits out some 'kernel-dev' files under /lib/modules/<ver>/build
INHIBIT_PACKAGE_DEBUG_SPLIT = "1"

# The NI kernel build includes on-target versioning tools that
# link against the gcc provided runtime
do_kernel_configme[depends] += "libgcc:do_populate_sysroot"

SRC_URI = "\
	${NILRT_GIT}/${GIT_KERNEL_REPO};protocol=https;branch=${KBRANCH} \
"
# Generically use the *latest* rev from the kernel source branch, if none is
# specified by a recipe.
SRCREV ?= "${AUTOREV}"
PV = "${LINUX_VERSION}+git${SRCPV}"
CVE_VERSION = "${KERNEL_VERSION}+git${SRCPV}"

LIC_FILES_CHKSUM = "file://COPYING;md5=6bc538ed5bd9a7fc9398086aedcd7e46"

# This checks ${PV} == version from kernel sources which our PV/AUTOREV breaks, so skip it.
KERNEL_VERSION_SANITY_SKIP = "1"

FILESEXTRAPATHS:prepend := "${THISDIR}/${KBUILD_FRAGMENTS_LOCATION}:"
KBUILD_DEFCONFIG:x64 = "nati_x86_64_defconfig"
KBUILD_DEFCONFIG:armv7a = "nati_zynq_defconfig"
KCONFIG_MODE = "--alldefconfig"

# autoload if installed
KERNEL_MODULE_AUTOLOAD += "ehci-hcd g_ether xilinx-xadcps"

# i915 video driver module options to disable render and display power saving
# disabling them improves real-time determinism
KERNEL_MODULE_PROBECONF += "i915"
module_conf_i915 = "options i915 enable_dc=0"

# radeon video driver module options to disable (broken) dynamic power management
KERNEL_MODULE_PROBECONF += "radeon"
module_conf_radeon = "options radeon dpm=0"

#create dtb-s fromt dts files for armv7a targets
DEPENDS:append = " rsync-native"

DEPENDS:append:x64 = " elfutils-native"

DEPENDS:append:armv7a = " dtc-native"

RDEPENDS:kernel-dev += "bash binutils gcc gcc-symlinks"

kernel_do_install:append() {
	rm ${D}/${KERNEL_IMAGEDEST}/System.map-${KERNEL_VERSION}
}

pkg_postinst_ontarget:${KERNEL_PACKAGE_NAME}-base:append:xilinx-zynq () {
	${NILRT_CONTAINER_MARKER}
}

# The base prerm reads the deployed FIT with fdtget, which ships in dtc.
RDEPENDS:${KERNEL_PACKAGE_NAME}-base:append:xilinx-zynq = " dtc"

pkg_prerm:${KERNEL_PACKAGE_NAME}-base:append:xilinx-zynq () {
	# nilrt-fit-guard: the cleanup hook removes only releases whose base carries this check.
	if [ "$1" = "remove" ] && [ -z "$D" ]; then
		${NILRT_CONTAINER_MARKER}
	fi
	if [ "$1" = "remove" ] && [ -z "$D" ] && [ ! -f /etc/natinst/nilrt-container ]; then
		if [ "`uname -r`" = "${KERNEL_VERSION}" ]; then
			echo "Error: Refusing to uninstall the running kernel ${KERNEL_VERSION}."
			exit 1
		fi
		# U-Boot boots the deployed FIT. Its release needs these modules, so
		# removing the base would leave the next boot without them. The FIT is
		# on the boot filesystem; if that is not mounted, the FIT cannot be
		# checked, so a missing FIT is not taken as safe.
		if [ ! -f /boot/linux_runmode.itb ] && ! awk '$2 == "/boot" { f = 1 } END { exit !f }' /proc/mounts; then
			echo "Error: Refusing to uninstall ${KERNEL_VERSION}; /boot is not mounted, so the deployed runmode image cannot be checked."
			exit 1
		fi
		if [ -f /boot/linux_runmode.itb ]; then
			desc=`fdtget -t s /boot/linux_runmode.itb / description 2>/dev/null || true`
			# The description is "<product>/<kver>/<machine>". If the release
			# field is empty or missing, the release the next boot needs is unknown.
			sel=
			case "$desc" in
			*/*/*) sel=${desc#*/}; sel=${sel%%/*} ;;
			esac
			if [ -z "$sel" ]; then
				echo "Error: Refusing to uninstall ${KERNEL_VERSION}; the deployed runmode image release cannot be read."
				exit 1
			fi
			if [ "$sel" = "${KERNEL_VERSION}" ]; then
				echo "Error: Refusing to uninstall ${KERNEL_VERSION}, which the deployed runmode image boots."
				exit 1
			fi
		fi
	fi
}

do_shared_workdir:append() {
	cp -rf ./* ${STAGING_KERNEL_BUILDDIR}
}

inherit nilrt-kernel-boot

# Publishes this release as the x64 boot target: kernel-versions and the boot
# link. The base and image packages can be installed in either order, or in
# separate transactions, so the base postinst and the image postinst both run
# this on a live target. It publishes once both are installed. Both are staged
# before anything live changes, and a failed publish rolls back the steps
# before it.
nilrt_publish_boot () {
	cd "$D/${KERNEL_IMAGEDEST}"

	# The image package is only recommended, so the base can be installed
	# without it. A link to a missing image would leave the boot target dangling,
	# so the existing boot state is kept.
	if [ ! -f "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ]; then
		echo "WARNING: $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}-${KERNEL_VERSION} is missing; boot state not changed"
		exit 0
	fi

	# mv into a directory succeeds without replacing the link, so the boot link
	# must not be a directory or point at one.
	if [ -d "${KERNEL_IMAGETYPE}" ]; then
		echo "ERROR: $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} is a directory or points at one; cannot switch to the new kernel image"
		exit 1
	fi

	# A bzImage that is a symlink is the boot target; a plain file is the kernel
	# booted before this package was installed. The list and the new boot link
	# are both staged before anything live changes. A failed publish rolls back
	# the steps before it.
	recovered=
	legacy=
	renamed=
	old=
	keep_old=
	${@nilrt_boot_chain_sh(d)}
	if [ -L "${KERNEL_IMAGETYPE}" ]; then
		if nilrt_boot_chain; then
			recovered=`basename "$boot_image"`
			case "$recovered" in "${KERNEL_IMAGETYPE}"-*) ;; *) recovered= ;; esac
		fi
	elif [ -f "${KERNEL_IMAGETYPE}" ]; then
		legacy=1
		recovered="${KERNEL_IMAGETYPE}-`uname -r`"
	elif [ -e "${KERNEL_IMAGETYPE}" ]; then
		echo "ERROR: $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} is neither a file nor a symbolic link"
		exit 1
	fi

	publish_fail() {
		rm -f kernel-versions.tmp "${KERNEL_IMAGETYPE}.new" "${KERNEL_IMAGETYPE}-`uname -r`.tmp"
		# The backup is the only copy of the previous list when a restore failed.
		[ -z "$old" ] || [ -n "$keep_old" ] || rm -f "$old"
		if [ -n "$renamed" ]; then
			rm -f "${KERNEL_IMAGETYPE}-`uname -r`"
		fi
		echo "ERROR: $1"
		exit 1
	}

	# Move the entry to the end so a same-release upgrade does not leave a
	# duplicate; the last entry is the boot target.
	# A missing list is normal, and grep exits 1 when no other entries remain.
	# Any other failure must not replace the existing list.
	rc=0
	if [ -e kernel-versions ]; then
		grep -vxF "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" kernel-versions >kernel-versions.tmp || rc=$?
	else
		true >kernel-versions.tmp || rc=2
	fi
	if [ "$rc" -le 1 ] && [ -n "$recovered" ] && [ "$recovered" != "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ]; then
		present=0
		grep -Fxqs "$recovered" kernel-versions.tmp || present=$?
		case "$present" in
		0) ;;
		1) echo "$recovered" >>kernel-versions.tmp || rc=2 ;;
		*) rc=2 ;;
		esac
	fi
	if [ "$rc" -le 1 ]; then
		echo "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" >>kernel-versions.tmp || rc=2
	fi
	if [ "$rc" -gt 1 ]; then
		publish_fail "could not stage $D/${KERNEL_IMAGEDEST}/kernel-versions"
	fi

	rm -f "${KERNEL_IMAGETYPE}.new"
	ln -s "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" "${KERNEL_IMAGETYPE}.new" || \
		publish_fail "could not stage $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}"

	# A plain bzImage is the kernel booted before this package. Keep it under its
	# release name with a hard link (copy if links are unsupported), so bzImage
	# stays in place until the final link rename. An existing versioned image,
	# such as the one this package just unpacked for the same release, is kept.
	if [ -n "$legacy" ] && [ ! -e "${KERNEL_IMAGETYPE}-`uname -r`" ]; then
		# Stage under a temporary name, so a partial copy never looks like a kept image.
		rm -f "${KERNEL_IMAGETYPE}-`uname -r`.tmp"
		{ ln "${KERNEL_IMAGETYPE}" "${KERNEL_IMAGETYPE}-`uname -r`.tmp" 2>/dev/null || \
			cp "${KERNEL_IMAGETYPE}" "${KERNEL_IMAGETYPE}-`uname -r`.tmp"; } || \
			publish_fail "could not keep existing $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} file"
		mv -f "${KERNEL_IMAGETYPE}-`uname -r`.tmp" "${KERNEL_IMAGETYPE}-`uname -r`" || \
			publish_fail "could not keep existing $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} file"
		renamed=1
	fi

	had_list=0
	if [ -e kernel-versions ]; then
		# Each update has its own backup, so a backup kept by an earlier failed
		# update is never overwritten. Copy rather than move, so the live list
		# stays until the staged list replaces it.
		{ old=`mktemp kernel-versions.old.XXXXXX` && cp -p kernel-versions "$old"; } || \
			publish_fail "could not back up $D/${KERNEL_IMAGEDEST}/kernel-versions"
		had_list=1
	fi
	if ! mv -f kernel-versions.tmp kernel-versions; then
		publish_fail "could not update $D/${KERNEL_IMAGEDEST}/kernel-versions"
	fi

	if ! mv -f "${KERNEL_IMAGETYPE}.new" "${KERNEL_IMAGETYPE}"; then
		if [ "$had_list" -eq 1 ]; then
			if ! mv -f "$old" kernel-versions; then
				keep_old=1
				echo "ERROR: could not restore $D/${KERNEL_IMAGEDEST}/kernel-versions; the previous list is kept in $D/${KERNEL_IMAGEDEST}/$old"
			fi
		else
			rm -f kernel-versions
		fi
		publish_fail "could not switch $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} to the new kernel image"
	fi
	[ -z "$old" ] || rm -f "$old"
}


pkg_postinst_ontarget:${KERNEL_PACKAGE_NAME}-base:append:x64 () {
	# Container marker, created before the safemode exit below.
	${NILRT_CONTAINER_MARKER}

	# The postinst is intended to be run when new kernels are installed
	# in runmode so that uninstalling them works correctly.
	# It does not make sense to run this on safemode. So skip.
	[ -f /etc/natinst/safemode ] && exit 0

	${nilrt_publish_boot}
}

pkg_prerm:${KERNEL_PACKAGE_NAME}-base:append:x64 () {
	cd "$D/${KERNEL_IMAGEDEST}"

	# Never remove the running kernel (e.g. via 'opkg autoremove' after an
	# upgrade); its modules are needed until the next boot. Containers report
	# the host's kernel release, so the check does not apply there.
	if [ "$1" = "remove" ] && [ -z "$D" ] && [ "`uname -r`" = "${KERNEL_VERSION}" ] && [ ! -f /etc/natinst/nilrt-container ]; then
		echo "Error: Refusing to uninstall the running kernel ${KERNEL_VERSION}."
		exit 1
	fi

	# The checks below only apply to removal. An upgrade keeps the boot state
	# that the postinst wrote, and a single-entry 'kernel-versions' must not
	# block it.
	[ "$1" = "remove" ] || exit 0

	# nilrt-selected-guard: the cleanup hook removes only releases whose base carries this check.
	# The cleanup hook checks the boot target before opkg takes its lock, so a
	# rollback in between can select the release it is removing. This check
	# runs under the lock and refuses that case.
	${@nilrt_boot_chain_sh(d)}
	if [ "$NILRT_KERNEL_AUTOREMOVE" = 1 ] && [ -L "${KERNEL_IMAGETYPE}" ]; then
		if ! nilrt_boot_chain || [ "`basename "$boot_image"`" = "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ]; then
			echo "Error: refusing to uninstall the selected boot kernel ${KERNEL_VERSION}."
			exit 1
		fi
	fi

	# Check that the current kernel image file (e.g. bzImage) is a symlink.
	# Its target is the boot entry to keep, so it is staged below rather than
	# written to the live 'kernel-versions' file. If the link cannot be
	# resolved, the kernel GRUB boots is unknown, so nothing is removed.
	recovered=
	if [ -L "${KERNEL_IMAGETYPE}" ]; then
		if ! nilrt_boot_chain; then
			echo "Error: cannot resolve $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}."
			echo "Refusing to uninstall kernel ${KERNEL_VERSION}"
			exit 1
		fi
		recovered=`basename "$boot_image"`
	else
		echo "Error: $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} is not a symlink."
		echo "Refusing to uninstall default kernel"
		exit 1;
	fi

	# Only regular, non-symlink versioned images are kept. A symlink or other
	# file would leave postrm pointing the boot link at something that is not a
	# kernel.
	valid_image() {
		case "$1" in "${KERNEL_IMAGETYPE}"-*) ;; *) return 1 ;; esac
		[ -f "$1" ] && [ ! -L "$1" ]
	}

	# Stage the new list in a temporary file. A copy made by cat reports read
	# errors, which the loop status does not. The live list is replaced only if
	# every read and write succeeds.
	ok=1
	if [ -e kernel-versions ]; then
		cat kernel-versions >kernel-versions.in 2>/dev/null || ok=0
	else
		true >kernel-versions.in || ok=0
	fi
	true >kernel-versions.tmp || ok=0
	if [ "$ok" -eq 1 ]; then
		have_recovered=0
		# The loop ends with a command that succeeds on a normal nonmatch, so a
		# nonzero loop status means the staged input could not be opened.
		while read line; do
			if valid_image "$line"; then
				echo "$line" >>kernel-versions.tmp || ok=0
			else
				echo "WARNING: kernel '$line' listed in '$D/${KERNEL_IMAGEDEST}/kernel-versions' is not a kernel image on disk" 1>&2
			fi
			if [ "$line" = "$recovered" ]; then
				have_recovered=1
			fi
		done <kernel-versions.in || ok=0
		if [ -n "$recovered" ] && [ "$have_recovered" -eq 0 ] && valid_image "$recovered"; then
			echo "$recovered" >>kernel-versions.tmp || ok=0
		fi
	fi
	rm -f kernel-versions.in
	if [ "$ok" -ne 1 ] || ! mv -f kernel-versions.tmp kernel-versions; then
		rm -f kernel-versions.tmp
		echo "Error: could not update $D/${KERNEL_IMAGEDEST}/kernel-versions"
		exit 1
	fi

	# Make sure a valid kernel image from another release remains. Count only
	# versioned images that exist on disk; the release being removed does not
	# count because its image may already be gone.
	remaining=0
	while read line; do
		[ "$line" = "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ] && continue
		valid_image "$line" && remaining=$((remaining + 1))
	done <kernel-versions
	if [ "$remaining" -lt 1 ]; then
		echo "Error: Refusing to uninstall last available kernel."
		exit 1
	fi
}

pkg_postrm:${KERNEL_PACKAGE_NAME}-base:append:x64 () {
	cd "$D/${KERNEL_IMAGEDEST}"

	# Only removal changes the boot state. An upgrade keeps the entry the
	# postinst wrote, which may be the boot target for the same release.
	[ "$1" = "remove" ] || exit 0

	# Remove kernel name from 'kernel-versions' file. We're
	# relying on the prerm script for sanity checks (e.g. bzImage
	# is a symlink we have another kernel to fall back to etc.)
	# The live list is replaced only if the filter and the rename both succeed.
	rc=0
	if [ -e kernel-versions ]; then
		grep -vxF "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" kernel-versions >kernel-versions.tmp || rc=$?
	else
		true >kernel-versions.tmp || rc=2
	fi
	if [ "$rc" -gt 1 ]; then
		rm -f kernel-versions.tmp
		echo "ERROR: could not update $D/${KERNEL_IMAGETYPE}/kernel-versions"
		exit 1
	fi

	# If the boot link points to this kernel, stage its replacement before the list
	# changes. A failure here leaves the list and the link as they were.
	relink=0
	${@nilrt_boot_chain_sh(d)}
	if [ -L "${KERNEL_IMAGETYPE}" ] && nilrt_boot_chain && [ "`basename "$boot_image"`" = "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ]; then
		fallback=`tail -n 1 kernel-versions.tmp` || fallback=
		if [ -z "$fallback" ] || ! rm -f "${KERNEL_IMAGETYPE}.new" || ! ln -s "$fallback" "${KERNEL_IMAGETYPE}.new"; then
			rm -f kernel-versions.tmp "${KERNEL_IMAGETYPE}.new"
			echo "ERROR: could not stage a fallback boot link in $D/${KERNEL_IMAGEDEST}"
			exit 1
		fi
		relink=1
	fi

	# The previous list is kept until the link has switched, so a failed switch can
	# restore it. Each update has its own backup, so a backup kept by an earlier
	# failed update is never overwritten.
	had_list=0
	old=
	if [ -e kernel-versions ]; then
		{ old=`mktemp kernel-versions.old.XXXXXX` && cp -p kernel-versions "$old"; } || {
			rm -f kernel-versions.tmp "${KERNEL_IMAGETYPE}.new"
			[ -z "$old" ] || rm -f "$old"
			echo "ERROR: could not back up $D/${KERNEL_IMAGEDEST}/kernel-versions"
			exit 1
		}
		had_list=1
	fi
	if ! mv -f kernel-versions.tmp kernel-versions; then
		rm -f kernel-versions.tmp "${KERNEL_IMAGETYPE}.new"
		[ -z "$old" ] || rm -f "$old"
		echo "ERROR: could not update $D/${KERNEL_IMAGEDEST}/kernel-versions"
		exit 1
	fi
	if [ "$relink" -eq 1 ] && ! mv -f "${KERNEL_IMAGETYPE}.new" "${KERNEL_IMAGETYPE}"; then
		rm -f "${KERNEL_IMAGETYPE}.new"
		if [ "$had_list" -eq 1 ] && ! mv -f "$old" kernel-versions; then
			echo "ERROR: could not restore $D/${KERNEL_IMAGEDEST}/kernel-versions; the previous list is kept in $D/${KERNEL_IMAGEDEST}/$old"
		fi
		echo "ERROR: could not switch $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} to $fallback"
		exit 1
	fi
	[ -z "$old" ] || rm -f "$old"
}

# The OE image postrm (kernel.bbclass) removes the boot link unconditionally,
# which leaves no boot image until the hook relinks it after opkg returns. Keep
# the link when it points at another release. The hook only prunes releases
# whose postrm carries this marker, so older packages are left alone.
python __anonymous() {
    if d.getVar('KERNEL_IMAGETYPE_SYMLINK') != '1':
        return
    guard = """# nilrt-link-guard
# The check below and the inherited unlink use paths relative to the current
# directory. The cleanup worker runs opkg from the boot directory, so resolve
# them from the target root.
cd "$D/" || exit 1
# An upgrade reinstalls the image; the new postinst owns the boot link.
[ "$1" = "remove" ] || exit 0
link=`readlink ${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE} 2>/dev/null` || link=
case "$link" in
"${KERNEL_IMAGETYPE}-${KERNEL_VERSION}"|"./${KERNEL_IMAGETYPE}-${KERNEL_VERSION}"|"${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}-${KERNEL_VERSION}") ;;
*) exit 0 ;;
esac
"""
    d.prependVar('pkg_postrm:%s-image-%s' % (d.getVar('KERNEL_PACKAGE_NAME'), d.getVar('KERNEL_IMAGETYPE_LOWER')), guard)

    # On x64 the base prerm does not run when only the image package (or its
    # metapackage) is removed, so refuse removal of the selected boot image.
    # Zynq boots the FIT, which the FIT package protects.
    prerm = """# nilrt-image-guard
""" + nilrt_boot_chain_sh(d) + """
if [ "$1" = "remove" ] && [ -L "$D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}" ]; then
    # This package owns its versioned image path. Removing it breaks the boot
    # link if any path in the chain is that one, not only the final image.
    if ! nilrt_boot_chain; then
        echo "Error: cannot resolve $D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}; refusing to remove ${KERNEL_IMAGETYPE}-${KERNEL_VERSION}."
        exit 1
    fi
    for hop in $boot_hops; do
        if [ "$hop" = "${KERNEL_IMAGETYPE}-${KERNEL_VERSION}" ]; then
            echo "Error: ${KERNEL_IMAGETYPE}-${KERNEL_VERSION} is the selected boot image. Remove the base package first."
            exit 1
        fi
    done
fi
"""
    # The inherited image postinst selects the image on a live install by
    # itself, even before the base for its release is installed, and without
    # updating kernel-versions. On a live x64 target the shared publish selects
    # it instead, together with the list, once the base is installed too. An
    # offline image build keeps the inherited link.
    postinst = """# nilrt-image-postinst
if [ -z "$D" ]; then
    [ -f /etc/natinst/safemode ] && exit 0
    if [ ! -f /var/lib/opkg/info/${KERNEL_PACKAGE_NAME}-${KERNEL_VERSION_PKG_NAME}.control ]; then
        echo "WARNING: ${KERNEL_PACKAGE_NAME}-${KERNEL_VERSION_PKG_NAME} is not installed; boot state not changed"
        exit 0
    fi
""" + d.getVar('nilrt_publish_boot', False) + """
    exit 0
fi
"""
    if d.getVar('MACHINE') == 'x64':
        d.prependVar('pkg_prerm:%s-image-%s' % (d.getVar('KERNEL_PACKAGE_NAME'), d.getVar('KERNEL_IMAGETYPE_LOWER')), prerm)
        d.prependVar('pkg_postinst:%s-image-%s' % (d.getVar('KERNEL_PACKAGE_NAME'), d.getVar('KERNEL_IMAGETYPE_LOWER')), postinst)
}

# The cleanup hook picks the packages of a release before opkg takes its lock,
# so a rollback or an explicit module install in between can change what is
# safe to remove. opkg runs each module's prerm under its lock, before the base
# that the modules depend on, and stops the whole transaction at the first
# refusal. This check refuses the same way for every module of the release, so
# no module is removed unless all of them can be. It only applies to removals
# that the hook starts. The hook removes a release only if all its modules
# carry this check.
NILRT_MODULE_PREFIX = "${KERNEL_MODULE_PACKAGE_PREFIX}${KERNEL_PACKAGE_NAME}-module-"
NILRT_MODULE_SUFFIX = "${@legitimize_package_name(d.getVar('KERNEL_MODULE_PACKAGE_SUFFIX'))}"

nilrt_module_selected:x64 () {
		${@nilrt_boot_chain_sh(d)}
		sel=
		if [ -L "$D/${KERNEL_IMAGEDEST}/${KERNEL_IMAGETYPE}" ] && nilrt_boot_chain; then
			sel=`basename "$boot_image"`
		fi
		case "$sel" in
		"${KERNEL_IMAGETYPE}-${KERNEL_VERSION}") ;;
		"${KERNEL_IMAGETYPE}"-*) sel=ok ;;
		esac
		if [ "$sel" != ok ]; then
			echo "Error: refusing to uninstall modules of ${KERNEL_VERSION}; it is the selected boot kernel, or the boot link cannot be resolved."
			exit 1
		fi
		# The base prerm and postrm rewrite kernel-versions in the boot directory,
		# after these modules are gone. Check now that this can be done, so a
		# read-only or full boot filesystem refuses before any module is removed.
		pf=`mktemp "$D/${KERNEL_IMAGEDEST}/kernel-versions.preflight.XXXXXX" 2>/dev/null` || pf=
		if [ -z "$pf" ] || ! cat "$D/${KERNEL_IMAGEDEST}/kernel-versions" >"$pf" 2>/dev/null; then
			[ -z "$pf" ] || rm -f "$pf"
			echo "Error: refusing to uninstall modules of ${KERNEL_VERSION}; $D/${KERNEL_IMAGEDEST}/kernel-versions cannot be rewritten."
			exit 1
		fi
		rm -f "$pf"
}

nilrt_module_selected:xilinx-zynq () {
		desc=`fdtget -t s /boot/linux_runmode.itb / description 2>/dev/null || true`
		sel=
		case "$desc" in
		*/*/*) sel=${desc#*/}; sel=${sel%%/*} ;;
		esac
		if [ -z "$sel" ] || [ "$sel" = "${KERNEL_VERSION}" ]; then
			echo "Error: refusing to uninstall modules of ${KERNEL_VERSION}; the deployed runmode image boots it, or its release cannot be read."
			exit 1
		fi
}

nilrt_module_guard () {
# nilrt-module-guard: the cleanup hook removes a release only if its modules carry this check.
# The checks mirror every refusal of the base prerm, so the base cannot refuse
# after its modules are gone. While opkg holds its lock, nothing they read
# changes except by this transaction, which removes modules before their base.
# The hook tags each transaction, so only its first module runs them.
stamp=/run/kernel-autoremove.checked
if [ "$1" = "remove" ] && [ -z "$D" ] && [ "$NILRT_KERNEL_AUTOREMOVE" = 1 ] && \
   { [ -z "$NILRT_KERNEL_AUTOREMOVE_TXN" ] || [ "`cat $stamp 2>/dev/null`" != "$NILRT_KERNEL_AUTOREMOVE_TXN" ]; }; then
	if [ "`uname -r`" = "${KERNEL_VERSION}" ]; then
		echo "Error: refusing to uninstall modules of the running kernel ${KERNEL_VERSION}."
		exit 1
	fi
	${nilrt_module_selected}
	# Every installed module of this release must still be auto-installed.
	# opkg writes its status file only when a transaction ends, so under the
	# lock the file holds the latest committed flags.
	if ! awk -v pre="${NILRT_MODULE_PREFIX}" -v suf="${NILRT_MODULE_SUFFIX}" '
		BEGIN { RS = ""; FS = "\n"; ok = 1 }
		{ name = ""; inst = 0; auto = 0
		  for (i = 1; i <= NF; i++) {
			if ($i ~ /^Package: /) name = substr($i, 10)
			if ($i ~ /^Status: / && $i !~ / not-installed$/) inst = 1
			if ($i == "Auto-Installed: yes") auto = 1
		  }
		  if (inst && !auto && index(name, pre) == 1 && length(name) > length(suf) &&
		      substr(name, length(name) - length(suf) + 1) == suf) ok = 0 }
		END { exit !ok }' /var/lib/opkg/status; then
		echo "Error: refusing to uninstall modules of ${KERNEL_VERSION}; one of them is no longer auto-installed."
		exit 1
	fi
	[ -z "$NILRT_KERNEL_AUTOREMOVE_TXN" ] || echo "$NILRT_KERNEL_AUTOREMOVE_TXN" >$stamp 2>/dev/null || true
fi
}

python nilrt_add_module_guard() {
    if not d.getVar('nilrt_module_selected'):
        return
    guard = d.getVar('nilrt_module_guard', False)
    prefix = d.getVar('NILRT_MODULE_PREFIX')
    for pkg in (d.getVar('PACKAGES') or '').split():
        if pkg.startswith(prefix):
            d.prependVar('pkg_prerm:%s' % pkg, guard + '\n')
}
PACKAGESPLITFUNCS += "nilrt_add_module_guard"
