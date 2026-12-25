# AppleCentauriBluetooth

N1 (J813, J815) Windows kernel driver: Beta ACIPC, native controller startup,
BTHX command/event and classic/LE ACL transport.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation.

On J815 (T8142, Windows 11 ARM64 26100) the radio starts, LE scanning finds
devices, a classic inquiry completes, and an LE mouse pairs and works. Classic
devices pair with Secure Connections: AirPods pair and play audio (A2DP).
Turning the radio off and on in Settings resets the controller in place; that
has not been tried on hardware. `UnsupportedFrames` counts the firmware's own
debug messages on ring 12 and is not an error.

Not implemented: SCO, so the microphone of a headset does not work (it also
needs an audio driver of its own); ISO, so no LE Audio; power-state recovery.
