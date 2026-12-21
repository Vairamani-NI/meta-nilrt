#!/bin/sh
# opkg post_invoke hook (ARM32): after a successful transaction, remove
# superseded kernel packages. The running kernel and the newest kernel (the
# one the next boot uses) are always kept.

# opkg runs this hook with its own PATH. A fixed system PATH keeps a writable
# directory on it from supplying a command this root hook runs.
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

# Nested 'opkg remove' runs this hook again; only the outer call prunes.
[ -n "$NILRT_KERNEL_AUTOREMOVE" ] && exit 0
[ -f /etc/natinst/safemode ] && exit 0
[ -f /etc/natinst/nilrt-container ] && exit 0

IMAGE_PREFIX=kernel-image-@KERNEL_IMAGETYPE_LOWER@-
LOCK=/run/kernel-autoremove.lock
REQUEST=/run/kernel-autoremove.request
# The ITB package version is "<kver>-r<rev>"; strip the revision.
newest_of() {
	itb=`opkg list-installed linux-nilrt-fitimage 2>/dev/null | awk '{print $3}'`
	echo "${itb%-r[0-9]*}"
}

# Print a kernel release in the form OE uses for package names
# (legitimize_package_name), so it can be compared with names from opkg.
pkgname() {
	echo "$1" | tr '[:upper:]_@,/' '[:lower:]-++-'
}

# Print the kernel release from the deployed FIT's root description, which is
# "<product>/<kver>/<machine>". Comparing the whole field avoids a substring
# hit, such as 6.18.1-rt1 inside 6.18.1-rt10.
fit_release() {
	d=`fdtget -t s /boot/linux_runmode.itb / description 2>/dev/null`
	d=${d#*/}
	echo "${d%%/*}"
}

# True if the deployed FIT (what U-Boot boots) is the newest installed kernel.
boot_ok() {
	[ "$(pkgname "$(fit_release)")" = "$newest" ] &&
		[ "$(pkgname "$(newest_of)")" = "$newest" ]
}

# Prune only releases older than the deployed FIT. A newer kernel installed
# before its FIT is deployed must not be treated as superseded.
older_than() {
	[ "$1" != "$2" ] || return 1
	[ "${1%-g*}" = "${2%-g*}" ] && [ "$1" != "${1%-g*}" ] && [ "$2" != "${2%-g*}" ] && return 1
	[ "`printf '%s\n%s\n' "$1" "$2" | sort -V | head -1`" = "$1" ]
}

# Print the packages that depend on $1, one per line.
dependents_of() {
	opkg whatdepends "$1" 2>/dev/null | awk -v p="$1" '
		/depends on / { t = $0; sub(/.*depends on /, "", t); split(t, b, " ")
			if (b[1] == p) { split($0, a, " "); print a[1] } }'
}

# True if package $1 is marked auto-installed in the opkg status database.
auto_installed() {
	awk -v p="$1" 'BEGIN { RS = ""; FS = "\n" }
		{ name = ""; auto = 0
		  for (i = 1; i <= NF; i++) {
			if ($i ~ /^Package: /) name = substr($i, 10)
			if ($i == "Auto-Installed: yes") auto = 1
		  }
		  if (auto && name == p) found = 1 }
		END { exit !found }' /var/lib/opkg/status
}

# True if package $1 is a module package built for release $2. Modules are named
# kernel-module-<name>-<release>.
module_of() {
	case "$1" in kernel-module-*-"$2") return 0 ;; esac
	return 1
}

# True if the installed base for release $1 has the FIT guard in its prerm.
# That prerm runs under opkg's lock and refuses the release the deployed FIT
# boots, so a rollback after boot_ok is caught there. Legacy bases lack it.
has_fit_guard() {
	grep -qs '# nilrt-fit-guard' "/var/lib/opkg/info/kernel-$1.prerm"
}

# True if the installed module package $1 rechecks the deployed FIT and the
# release's Auto-Installed flags in its prerm, under opkg's lock.
module_guarded() {
	grep -qs nilrt-module-guard "/var/lib/opkg/info/$1.prerm"
}

# Set when opkg could not take its lock, so the worker retries the pass.
locked=0

# Run 'opkg remove' on the packages in $@ as one transaction. Sets 'locked' if
# opkg could not take its lock, and returns opkg's status. Explicit names only:
# --autoremove could also sweep unrelated orphan dependencies.
opkg_remove() {
	# The ID lets the module guards run their checks once per transaction.
	txn=`cat /proc/sys/kernel/random/uuid 2>/dev/null`
	out=`NILRT_KERNEL_AUTOREMOVE=1 NILRT_KERNEL_AUTOREMOVE_TXN=$txn opkg remove "$@" </dev/null 2>&1`
	rc=$?
	rm -f /run/kernel-autoremove.checked
	echo "$out" | logger -t kernel-autoremove
	case "$out" in *"Could not lock"*|*"privilege lock"*) locked=1 ;; esac
	return $rc
}

# Remove one superseded release. The base goes first with its auto-installed
# modules, whose prerms recheck the deployed FIT and their flags under opkg's
# lock. The image metapackage and the versioned @KERNEL_IMAGETYPE@ payload follow
# in a second transaction; U-Boot boots the FIT, not that file. Skipped if an
# explicitly installed package still needs the kernel base.
remove_release() {
	kver=$1
	base="kernel-$kver"
	meta="kernel-image-$kver"
	payload="$IMAGE_PREFIX$kver"
	# A legacy payload postrm removes the boot link unconditionally, even when it
	# points at another release, so that release is kept.
	if echo "$installed" | grep -Fqx "$payload"; then
		grep -qs nilrt-link-guard "/var/lib/opkg/info/$payload.postrm" || return
	fi

	pass1=
	if echo "$installed" | grep -Fqx "$base"; then
		# Legacy bases have no FIT guard in their prerm, so the lock-time check cannot run for them.
		has_fit_guard "$kver" || return
		keep=0
		for dep in `dependents_of "$base"`; do
			case " $pass1 $meta $payload " in *" $dep "*) continue ;; esac
			# Only this release's auto-installed, guarded modules go with it. Any
			# other dependent still needs the kernel base, so the release is kept.
			if module_of "$dep" "$kver" && auto_installed "$dep" && module_guarded "$dep"; then
				pass1="$pass1 $dep"
			else
				keep=1
			fi
		done
		[ "$keep" = 0 ] || return
		pass1="$pass1 $base"
	fi
	pass2=
	for dep in "$meta" "$payload"; do
		echo "$installed" | grep -Fqx "$dep" && pass2="$pass2 $dep"
	done

	if [ -n "$pass1" ]; then
		# Re-check the boot target right before removing, in case a transaction changed it.
		boot_ok || return
		opkg_remove $pass1 || return
	fi
	if [ -n "$pass2" ]; then
		boot_ok || return
		opkg_remove $pass2
	fi
}

prune() {
	newest=`newest_of`
	[ -n "$newest" ] || return
	newest=`pkgname "$newest"`
	# Nothing to prune unless the deployed FIT is the newest kernel.
	boot_ok || return

	running=`pkgname "$(uname -r)"`
	installed=`opkg list-installed 'kernel-*' 2>/dev/null | awk '{print $1}'`
	# Only act if the exact newest kernel base is installed; otherwise the parse
	# is wrong and nothing should be removed.
	echo "$installed" | grep -Fqx "kernel-$newest" || return

	# Kernel versions come from the kernel-<kver> base and kernel-image-<kver> packages.
	kvers=`echo "$installed" | sed -n -e 's/^kernel-\([0-9][^ ]*\)$/\1/p' -e 's/^kernel-image-\([0-9][^ ]*\)$/\1/p' | sort -u`
	for kver in $kvers; do
		[ "$kver" = "$running" ] && continue
		[ "$kver" = "$newest" ] && continue
		older_than "$kver" "$newest" || continue
		remove_release "$kver"
	done
}

if [ "$1" = "--worker" ]; then
	# Only one worker runs at a time. Each transaction leaves a request, and
	# the running worker rescans until none is left, so a transaction that
	# finishes during a pass is still handled.
	exec 9>"$LOCK" || exit 0
	while flock -n 9; do
		while [ -e "$REQUEST" ]; do
			rm -f "$REQUEST" || exit 0
			# Another opkg command can hold the lock, and opkg does not wait
			# for it. Retry the pass until the lock is free (up to 10 minutes).
			tries=0
			while :; do
				locked=0
				prune
				[ "$locked" = 1 ] || break
				tries=$((tries + 1))
				[ "$tries" -lt 60 ] || break
				sleep 10
			done
		done
		flock -u 9
		# A request made after the last check, while this worker still held
		# the lock, is picked up here.
		[ -e "$REQUEST" ] || break
	done
	exit 0
fi

# Nothing to prune unless U-Boot has a deployed FIT to boot from.
[ -f /boot/linux_runmode.itb ] || exit 0

# Detach the removal so opkg's post_invoke timeout cannot interrupt it.
touch "$REQUEST" || exit 0
# The inherited working directory can be deleted by opkg; move off it first.
cd / || exit 0
setsid sh "$0" --worker </dev/null >/dev/null 2>&1 &
exit 0
