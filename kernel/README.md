# Kernel patch: keep peripheral interrupts off the isolated core

`isolcpus=3` keeps tasks off core 3, but not peripheral interrupts. On the Pi 3 (BCM2837) the Raspberry Pi
kernel deals every peripheral ("GPU") interrupt round-robin to the active cores: each ack calls
`bcm2836_arm_irqchip_spin_gpu_irq()` (`drivers/irqchip/irq-bcm2836.c`), which moves the ARM-local GPU
routing register (`0x4000000c`, bits 1:0) to the next active core. That is also why
`/proc/irq/*/smp_affinity` cannot be set on this SoC (`Operation not permitted`).

So core 3 took a quarter of all of them, about 2,100 USB (`dwc_otg`) interrupts a second plus the UART, the SD
card and the kernel's own PPS interrupt, which fires at the very edge ppspoll is timing. Measured on
2026-12-25, those were nearly all of ppspoll's drops (edge stalls ≈ the kernel PPS interrupts that landed on
core 3, minute by minute).

`0001-irq-bcm2836-skip-isolated-cpus.patch` makes the rotation skip CPUs for which `cpu_is_isolated()` is true
(`isolcpus=` or an isolated cpuset partition), stepping one CPU at a time so the others share evenly. With
`isolcpus=3`, interrupts rotate over cores 0–2 and core 3 gets none. Cost: two bit tests per interrupt.

## Result (Pi 3B, readsb streaming, 2026-12-25)

| | stock kernel | patched |
|---|---|---|
| core-3 interrupts (USB / UART / SD / PPS) | ≈25 % of each | 0 |
| ppspoll pulses dropped | 36 % (normal); 70 % on a bad day | 11–15 % |
| edge stalls (kernel PPS IRQ on core 3) | ≈15 /min | ≈2 /min |
| loop period, per-pulse noise | 92 ns, ≈32 ns | unchanged |
| chrony PPSP std dev | 54–86 ns | 35–48 ns |

The rest of the drops are bus contention from the other cores (a bent pre-edge line), which no routing can
avoid.

A user-space alternative (ppspoll writing the routing register itself on every poll iteration) also worked,
but slowed the poll loop from 92 to 145 ns and raised per-pulse noise from 32 to 47 ns, eating most of the
gain.

## Build (cross-compile on an x86_64 host)

Use the exact source the running kernel came from: the commit is in
`/usr/share/doc/linux-image-$(uname -r)/changelog.Debian.gz` ("Linux commit: …"), the config in
`/boot/config-$(uname -r)`.

```sh
git init linux && cd linux
git remote add origin https://github.com/raspberrypi/linux.git
git fetch --depth 1 origin <commit> && git checkout FETCH_HEAD
git apply ../0001-irq-bcm2836-skip-isolated-cpus.patch
cp /path/to/config-$(uname -r) .config
./scripts/config --set-str LOCALVERSION "-v8-isol"      # own module directory, stock kernel untouched
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image modules
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- INSTALL_MOD_PATH=../stage INSTALL_MOD_STRIP=1 modules_install
```

Needs a cross GCC (Debian/Ubuntu `gcc-aarch64-linux-gnu`, or Arm's GNU toolchain `aarch64-none-linux-gnu`),
bison, flex, bc, libssl-dev, libelf-dev. GCC 12 matches Raspberry Pi OS's own build. A 12-thread desktop needs
≈30–40 min for the full build; afterwards a change to this one file rebuilds in under a minute.

## Install on the Pi

```sh
cp -r stage/lib/modules/6.12.*-v8-isol /lib/modules/ && depmod -a <release>
cp arch/arm64/boot/Image /boot/firmware/kernel8-isol.img
echo 'kernel=kernel8-isol.img' >> /boot/firmware/config.txt
reboot
```

No initramfs is needed (ext4 and the SD-card driver are built in). To go back, delete the `kernel=` line. Check:

```sh
uname -r                                   # …-v8-isol
grep -E 'dwc_otg|uart|mmc0|pps' /proc/interrupts   # CPU3 column stays 0
```

An `apt` kernel upgrade installs a new `kernel8.img` but this `kernel=` line keeps booting the patched one
(with its own modules). Rebuild from the new commit when upgrading.
