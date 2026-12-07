# agx16: the M4 (T8132, G16G, firmware 25G83) GPU core

A copy of `windows-boot-air/agx16` (MIT): the hardware-validated G16G firmware session
(InitData, PPL handoff, RTKit, InitData READY, scheduling-context registration), the compute
and render encoders. It is a port of aurora-silicon/linux g16 (GPL-2.0-only OR MIT, used under
MIT). AppleAgxWddm's J715 profile (`km/AppleAgxWddmJ715Gpu.c`) runs it behind the agx3 boot API
(`core/agxw_g16_boot.c`).

Keep it in step with the original: change `windows-boot-air/agx16` first, then copy.
