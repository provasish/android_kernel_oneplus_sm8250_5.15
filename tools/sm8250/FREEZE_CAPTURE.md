# Capturing SM8250 freezes

Use the rebuilt `oplus_kmsg_wb.ko` with its matching kernel. A source
commit does not replace the module in a packed boot image. Keep an
unmodified boot image and archive the tested kernel, modules and hashes.
This procedure needs a rooted test phone. Select its serial explicitly.

## Before reproduction

Run the following from a host shell with SERIAL set to the chosen phone.
Use a new capture directory for each run. The module parameter is off by
default. Setting it affects only this boot. A diagnostic boot can also
pass `freeze_diag=1` to insmod. Sampling wakes idle CPUs, changes timing,
exposes task names and kernel symbols, and increases log and UFS traffic.
Avoid using it for power measurements or continuous deployment.

```sh
: "${SERIAL:?select the test phone}"
mkdir -m 700 capture && cd capture || exit 1
adb -s "$SERIAL" shell 'getprop ro.product.model; getprop ro.boot.slot_suffix; uname -a; cat /proc/sys/kernel/random/boot_id; cat /sys/devices/system/cpu/online; cat /proc/sys/kernel/printk' > before.txt
adb -s "$SERIAL" shell su -c 'dmesg' > before.dmesg
grep -E 'op_kernel_log|ramoops|pstore' before.dmesg
adb -s "$SERIAL" shell "su -c 'echo 1 > /sys/module/oplus_kmsg_wb/parameters/freeze_diag && cat /sys/module/oplus_kmsg_wb/parameters/freeze_diag'"
sleep 5
adb -s "$SERIAL" shell su -c dmesg | grep OPFZ1 | tail -16 | tee armed.txt
```

Check for Y and advancing samples with ready=1, matching nonzero boot
and sid, and advancing wb_ns. Save armed.txt outside the phone. Check
the actual opened label, block-device identity and size on this boot.
If the open message has wrapped, verify the by-name targets against the
device used by the writer before choosing a partition. Do not assume
that two reserve5 labels alias the same device.

If still responsive after the test, disable the timers with

```sh
adb -s "$SERIAL" shell "su -c 'echo 0 > /sys/module/oplus_kmsg_wb/parameters/freeze_diag'"
```

## Recover promptly after reset

Record how the phone restarted. Collect pstore on the first accessible
boot before another restart or log cleanup. A root recovery shell may
need the same commands without su. Never write to the partition.
Set LABEL to the verified GPT label. Check for matching hashes with a
stable source when possible. A live writer can change pages during the
read. Keep the raw dump even if parsing fails.

```sh
adb -s "$SERIAL" shell 'uname -a; cat /proc/sys/kernel/random/boot_id' > after.txt
adb -s "$SERIAL" exec-out "su -c 'tar -C /sys/fs/pstore -cf - .'" > pstore.tar
tar -tf pstore.tar
case "$LABEL" in
    kernel_log|oplusreserve5|opporeserve5) ;;
    *) exit 1 ;;
esac
adb -s "$SERIAL" shell "su -c 'blockdev --getsize64 /dev/block/by-name/$LABEL'"
adb -s "$SERIAL" exec-out "su -c 'cat /dev/block/by-name/$LABEL'" > partition.img
wc -c partition.img
sha256sum partition.img pstore.tar > SHA256SUMS
```

Compare the byte count with the block size reported above. Set TOOLS to
the absolute path of tools/sm8250. Use kernel_log for the checksummed
33,161,216-byte 8T layout and reserve5 for the legacy raw PHOENIX writer
on either reserve5 spelling. For a 16,781,312-byte extract beginning at
the 4 MiB PHOENIX header append -ring to the layout. Never pass a single
slot as a partition. For a full kernel_log image use parse_kernel_log.py
to recover the surrounding kmsg as well.

```sh
python3 "$TOOLS/parse_freeze.py" "$LAYOUT" partition.img > samples.jsonl
if [ "$LAYOUT" = kernel_log ]; then
    python3 "$TOOLS/parse_kernel_log.py" partition.img --output-dir logs
fi
tar -xOf pstore.tar ./console-ramoops-0 > console.txt
python3 "$TOOLS/parse_freeze.py" console console.txt > console.jsonl
```

Use the actual console filename listed in the archive. Preserve all
dmesg-ramoops records too. The freeze parser exits 1 for no valid
samples and 2 for input errors. Match both boot and sid to armed.txt.
A header often already describes the *next* boot. Old valid records can
remain in reused slots. CRC checks detect corruption, not forgery.

## Interpretation

Each CPU runs a pinned one-second hard timer. Normal reports are spaced
at least two seconds apart. A late heartbeat or writer increases the
report rate to once per tick. Monotonic nanoseconds exclude suspend.
A set bit N in stale_mask means this observer saw CPU N's last timer
tick more than four seconds ago. A growing ns minus wb_ns indicates
that the writer has not started a new drain iteration. It can be busy
draining, blocked in I/O or unable to run. Neither indicator proves a
deadlock. The sampled task name is best effort. The bounded local stack
includes timer and interrupt frames and may truncate before the task.

A CPU with interrupts masked cannot sample itself. Its last stack may
predate the fault. If every CPU stops, only previously persisted records
survive. Deferred printk still requires console progress and appropriate
log level for ramoops (INFO for periodic samples, ERR for late samples).
Panic dumps require reaching kmsg_dump. Cold reset may erase RAM. No
panic or reset is forced. For exact stopped PCs on a global hard lock,
use independently validated hardware watchdog dump or external debug
support. A silent tail cannot identify the offending lock.
