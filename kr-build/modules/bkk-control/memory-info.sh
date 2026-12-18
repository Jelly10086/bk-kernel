#!/system/bin/sh
set -eu

node() { cat "$1" 2>/dev/null || :; }

zs=$(node /sys/module/zsmalloc/version)
zr=$(node /sys/module/zram/version)
disk=/sys/block/zram0
state=unverified
if [ "$zs" = bkk-zs1 ] && [ "$zr" = bkk-zram1 ]; then
    state=unavailable
    if [ -d "$disk" ]; then
        state=inactive
        if [ "$(node "$disk/initstate")" = 1 ] &&
            awk '($1 == "/dev/block/zram0" || $1 == "/dev/zram0") &&
                 $2 == "partition" && $3 + 0 > 0 { found=1 }
                 END { exit !found }' /proc/swaps; then
            state=active
        fi
    fi
fi
printf 'state=%s\nkernel=%s\nzsmalloc.version=%s\nzram.version=%s\n' "$state" "$(uname -r)" "$zs" "$zr"
for field in backing_dev writeback_limit_enable writeback_limit writeback_batch_size compressed_writeback auto_recompress bd_stat; do
    printf '%s=%s\n' "$field" "$(node "$disk/$field")"
done
printf 'recomp_algorithm=%s\n' "$(node "$disk/recomp_algorithm" | tr '\n' ' ' | sed 's/[[:space:]]*$//')"
[ "${1:-inspect}" != status ] || exit 0

for key in ro.product.device ro.soc.model ro.build.fingerprint ro.vendor.build.fingerprint sys.boot_completed; do
    printf '%s=%s\n' "$key" "$(getprop "$key")"
done
for name in zsmalloc zram; do
    path=/sys/module/$name/srcversion
    [ ! -r "$path" ] || printf '%s.srcversion=%s\n' "$name" "$(cat "$path")"
    for file in /system_dlkm/lib/modules/*/kernel/mm/"$name.ko" \
                /system_dlkm/lib/modules/*/kernel/drivers/block/zram/"$name.ko" \
                /vendor_dlkm/lib/modules/"$name.ko"; do
        [ ! -f "$file" ] || sha256sum "$file"
    done
done
cat /proc/swaps
for disk in /sys/block/zram*; do
    [ -d "$disk" ] || continue
    /system/bin/ls -lZ "$disk/" 2>/dev/null || ls -l "$disk/"
    for node in initstate disksize comp_algorithm recomp_algorithm auto_recompress backing_dev writeback_limit_enable \
        writeback_limit writeback_batch_size compressed_writeback bd_stat mm_stat low_compress_ratio time_list pages_life \
        origin_pages_max wb_pages_max avg_size idle_stat new_stat; do
        [ ! -r "$disk/$node" ] || printf '%s/%s=%s\n' "$disk" "$node" "$(cat "$disk/$node")"
    done
done
for file in /system/etc/init/*.rc /system_ext/etc/init/*.rc /vendor/etc/init/*.rc \
            /odm/etc/init/*.rc /vendor/etc/fstab.* /odm/etc/fstab.*; do
    [ ! -f "$file" ] || grep -inHE 'zram|extm|swapon_all' "$file" || :
done
dmesg 2>/dev/null | grep -iE 'zram|zsmalloc|extm|adding .* swap' | tail -n 100
logcat -b system -b main -d -v monotonic 2>/dev/null |
    grep -iE 'zram|extm(service|manager)|swapon_all' | tail -n 100
