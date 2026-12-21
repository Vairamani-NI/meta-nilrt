# Shell helpers shared by the x64 kernel package scripts and the kernel cleanup
# hook, so that both read the boot link the same way.

# nilrt_boot_chain follows the boot link the way GRUB does: GRUB's root is
# nibootfs, mounted at /boot, so an absolute target resolves from $D/boot rather
# than from /. It sets boot_image to the image GRUB loads and boot_hops to the
# name of every path in the chain, the image last. It fails if the chain is
# broken, loops, or does not end at a regular file.
def nilrt_boot_chain_sh(d):
    # The hop count avoids shell arithmetic, which BitBake's shell parser
    # rejects in shell variables.
    link = '$D/%s/%s' % (d.getVar('KERNEL_IMAGEDEST'), d.getVar('KERNEL_IMAGETYPE'))
    lines = [
        'nilrt_boot_chain() {',
        '\tboot_image="%s"' % link,
        '\tboot_hops=',
        '\tn=',
        '\twhile [ -L "$boot_image" ]; do',
        '\t\tn="$n."',
        '\t\tcase "$n" in .........) return 1 ;; esac',
        '\t\tt=`readlink "$boot_image" 2>/dev/null` || return 1',
        '\t\t[ -n "$t" ] || return 1',
        '\t\tcase "$t" in',
        '\t\t/*) boot_image="$D/boot$t" ;;',
        '\t\t*) boot_image="`dirname "$boot_image"`/$t" ;;',
        '\t\tesac',
        '\t\tboot_hops="$boot_hops `basename "$boot_image"`"',
        '\tdone',
        '\t[ -f "$boot_image" ]',
        '}',
    ]
    return '\n'.join(lines)
