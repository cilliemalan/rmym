# A kernel can be booted without firmware, by an SBI built into mym

mym contained no firmware and no SBI (BEH-BOOT-004), so booting Linux took two guest files and an address: OpenSBI, built for mym, and the kernel as raw bytes at the address that firmware had been built to jump to. Every embedder had to build and ship firmware, and keep it matched to the kernel's load address. We reversed the requirement for one case: when the frontend loads a kernel, mym starts it in S-mode itself and answers its SBI calls.

There are now two ways to boot, and a machine is in exactly one of them:

- **Firmware boot** is what there was, unchanged and still what a machine does unless told otherwise. The guest supplies everything that runs and starts in M-mode.
- **Kernel boot** is selected by loading a kernel and by nothing else. The kernel is a flat RISC-V boot image (`Image`), placed where its header asks. The hart starts in S-mode in the state OpenSBI would have left it in, and an `ecall` from S-mode is answered by mym, on the host. No M-mode code runs in the machine.

The SBI is written for what a Linux kernel does on this machine, not for completeness. It reports specification version 2.0 and has the base, timer, system reset and debug console extensions; every other extension is reported absent, which the specification allows and Linux handles. Version 2.0 is the lowest that has the debug console, and stops Linux probing for extensions that came later.

Alternatives considered:

- **OpenSBI's `fw_dynamic`**, told where the kernel is by mym. It would have removed the address but not the firmware, and needed mym to know the firmware's boot structure and to leave it room to grow the device tree.
- **OpenSBI's `fw_payload`**, with the kernel linked into the firmware. One file and no change to mym, but the firmware is rebuilt for every kernel.
- **A firmware of our own**, as guest code carried inside mym. It keeps the emulator purely architectural, at the price of a guest binary, and a RISC-V toolchain, in the build of every host.

## Consequences

mym now owns the correctness of an SBI. It is kept small on purpose: about what OpenSBI spends on trap entry alone.

Kernel boot does not exercise M-mode, PMP or trap delegation as firmware does, so the boot of stock OpenSBI with a stock kernel stays a test (BEH-BOOT-005), beside a boot of the same kernel with no firmware.

The reference simulator has no such SBI, so kernel boot is not compared with it instruction by instruction. An SBI call is one retired `ecall` in the trace, and kernel boot is compared between tiers, hosts and runs by state digest like everything else.

A trap that would be taken in M-mode has nowhere to go. Everything that can be delegated to S-mode is, and what is left ends the slice with a fatal error.

The SBI keeps no state of its own: the timer's deadline is `stimecmp`, console bytes are the UART's, a shutdown is the power device's request. A digest or a snapshot of the machine therefore needs nothing new.

The implementation ID it reports, `0x6d796d`, is not in the SBI specification's registry. Registering one is left until something needs it.

The initrd and the command line are entries of the device tree mym generates, so they can be given in firmware boot as well.

### Several harts

Done with milestone 4. A kernel built for several harts needs the IPI, remote fence and hart state management extensions, and has them. Hart 0 enters the kernel and the others are stopped until it starts them, which is what a kernel expects of firmware that has hart state management. Which harts are started is state of the harts, so the SBI still has none of its own. A call that acts on another hart posts to it, and the hart acts on its own thread ([ADR-0009](0009-harts-ask-one-another-by-posting.md)).

### Left for later

- **A registered implementation ID.**

### Not done

- Shipping a kernel or firmware with mym. An embedder builds a kernel; `tests/guest/linux` is a worked example.
- Compressed kernels (`Image.gz`), ELF kernels (`vmlinux`) and EFI. The frontend decompresses.
- The `fw_payload` and `fw_dynamic` variants above.
- SBI extensions Linux does not need here: the legacy calls, firmware features, performance monitoring, steal time, suspend.
