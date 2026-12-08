# AppleAgxWddm J715 boot probe (phase A of the M4 GPU port)

Glass's GPU driver, `AppleAgxWddm`, with this fork's J715 backend (`km/AppleAgxWddmJ715*.c`, `g16/`), run once to
check that it can start the M4 GPU firmware (G16G, firmware 25G83) the way our agx16 driver does.

`AppleAgxWddmJ715Probe.inf` installs it as a root device, `ROOT\AGXWJ715`, in the boot-probe mode on the J715
profile. Installed like that it touches no hardware. One boot runs the probe:

1. Install the package (test-signed). Its first start stops before any register access and records
   `AgxwBootOutcome = 0xC00000A3` (not armed) in the device's driver key.
2. For the next boot only: no other driver may boot the GPU (the M4's GPU firmware boots once per power-on; for
   agx16kmd set its service value `GpuBoot` to 0), and the driver key gets `AgxwBootArm = 0x47313742` ('G17B').
3. Restart. During start-up the probe deletes the arm, boots the GPU firmware through the agx16 session, runs one
   compute job, records `AgxwJ715Probe` (struct `agxw_j715_probe`), `AgxwBootTrace` and `AgxwBootOutcome`, and
   fails its start on purpose: no adapter is published and the display driver already on the panel keeps it.
4. Read the values, remove the device, and turn the other driver's GPU boot back on.

Status: built, staged for the J715; not yet run.
