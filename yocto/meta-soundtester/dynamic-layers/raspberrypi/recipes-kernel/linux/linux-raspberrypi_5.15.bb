# Pinned Raspberry Pi 5.15 kernel.
#
# WHY THIS EXISTS: the Audio Injector Octo does not work on any 6.x Raspberry Pi kernel.
# The card probes and enumerates, but playback is a distorted rhythmic pulsing noise and
# capture is noise (Audio-Injector/Octo#64, raspberrypi/firmware#1884 — still open;
# raspberrypi/linux#6909 was closed "not planned", the vendor is inactive). 5.15.92 is the
# last kernel the community has verified working with this card.
#
# meta-raspberrypi/scarthgap ships only 6.1/6.6/6.12, so the 5.15 recipe is carried here.
# It is a copy of meta-raspberrypi's kirkstone linux-raspberrypi_5.15.bb, minus the
# kirkstone-only Wi-Fi certificate patches (they are not in scarthgap's files/ directory).
#
# UNVERIFIED: building a 5.15 tree with scarthgap's newer toolchain is the riskiest step
# in this whole image. Milestone 0 must prove it. If it fights the toolchain, build the
# whole stack on the kirkstone branch set instead (the evidence was collected in
# docs/octo-known-issues.md: `git show 13ea712^:docs/octo-known-issues.md`).

LINUX_VERSION ?= "5.15.92"
LINUX_RPI_BRANCH ?= "rpi-5.15.y"
LINUX_RPI_KMETA_BRANCH ?= "yocto-5.15"

SRCREV_machine = "14b35093ca68bf2c81bbc90aace5007142b40b40"
SRCREV_meta = "509f4b9d68337f103633d48b621c1c9aa0dc975d"

KMETA = "kernel-meta"

# linux-raspberrypi.inc adds file://default-cpu-governor.cfg (and, behind MACHINE_FEATURES,
# vc4graphics.cfg / wm8960.cfg / initramfs-image-bundle.cfg) to SRC_URI. Those fragments live
# in meta-raspberrypi's own files/ directory, which is not on this recipe's FILESPATH because
# the recipe lives in meta-soundtester. They are copied into files/ here so the recipe is
# self-contained; without them bitbake fails at parse time with "file could not be found".
FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI = " \
    git://github.com/raspberrypi/linux.git;name=machine;branch=${LINUX_RPI_BRANCH};protocol=https \
    git://git.yoctoproject.org/yocto-kernel-cache;type=kmeta;name=meta;branch=${LINUX_RPI_KMETA_BRANCH};destsuffix=${KMETA} \
    file://octo.cfg \
    file://gcc13-compat.cfg \
    file://0001-ASoC-audioinjector-octo-set-the-card-owner.patch \
    file://0002-ASoC-bcm2835-i2s-only-report-SYNC-error-when-clock-master.patch \
    file://0003-ASoC-cs42xx8-defer-probe-while-the-codec-is-held-in-reset.patch \
    file://0004-pinctrl-bcm2835-set-several-GPIO-outputs-in-one-write.patch \
    file://0005-ASoC-audioinjector-octo-start-the-clocks-after-both-directions-are-enabled.patch \
"

# Five kernel fixes: two keep false alarms out of the kernel log, one keeps the card, two keep
# its channels where they belong.
#
# 0001: the Octo machine driver forgets .owner on its snd_soc_card, so every boot trips
#       WARN_ON(!module) in snd_card_new() and taints the kernel with a backtrace through the
#       audio probe path.
#
# 0002: bcm2835-i2s verifies its FIFO clear by polling the CS_A SYNC bit — a check its own
#       source has always annotated "FIXME: This does not seem to work for slave mode!". The
#       Octo's FPGA is the BCLK/LRCLK master, so the Pi *is* the slave, the poll always times
#       out, and "I2S SYNC error!" is printed on every stream setup. The FIFO clear is fine (it
#       needs 2 bit-clocks; the timeout spin takes far longer), only the verification is
#       impossible — so the error is reported only when we own the clock. "I2S SYNC error!" is
#       also the symptom of the card's real TDM slot-rotation fault, which this daemon raises a
#       UI banner on; a false one on every boot teaches the operator to ignore the real one.
#
# 0003: the Octo's machine driver pulses the codec's reset for 1.5 s in its probe, and a CS42448
#       probe that lands inside the pulse is NACKed and gives up for good: no sound card. Load order
#       decides it; with the Bluetooth modules loading alongside it lost on every boot tried. The
#       codec now defers instead, and is probed again once the pulse is over.
#
# 0004: pinctrl-bcm2835 has no .set_multiple, so a GPIO array is set one line at a time. The
#       Octo's FPGA reads its four rate-select lines as one code, and on the way from stopped
#       (0000) to 96 kHz (1110) it saw 22.05 kHz and 88.2 kHz first. Now one GPSET/GPCLR write.
#
# 0005: the TDM slot rotation. The FPGA clocks each 8-slot TDM frame as four I2S frames on the
#       Pi's side, and the Pi's I2S block (clock slave) starts on whichever comes next after it
#       is enabled. The machine driver started the clocks (or kept them running) before the I2S
#       block was enabled, so every stream start put the inputs and the outputs on a random pair
#       of slots, independently: two connected inputs could land in the two empty slots and read
#       silence, and the OUT->IN latency jumped. Now the clocks are stopped when a stream starts
#       and started again by a second codec DAI on the link, which the core triggers after the
#       CPU DAI, once both linked directions are enabled: both begin on slot 0, every time.
#       Keep the overlay's non-stop-clocks: the I2S FIFO clear in prepare needs the bit clock.

require recipes-kernel/linux/linux-raspberrypi.inc

KERNEL_DTC_FLAGS += "-@ -H epapr"

COMPATIBLE_MACHINE = "^rpi$"
