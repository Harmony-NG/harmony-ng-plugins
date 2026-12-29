# Verification — 0.1.3 (adaptive startup readiness)

| Check | Outcome |
|---|---|
| Authoritative protocol and official IPC/BLE API | Unchanged from pinned sources documented in README; wake and key bytes, command names, and HDMI/shutdown sequences preserved |
| Host build | Passed, C99, -Wall -Wextra -Werror -Wformat=2 |
| Virtual-clock simulated I/O | Passed all 18 groups, including immediate/delayed/intermittent TCP readiness, legacy delay ignored, empty probes, consecutive successes, refusal, pending connection timeout and SO_ERROR, cancellation during probe, overall deadline, no stale HDMI, plus all original wake and key tests |
| AddressSanitizer + UndefinedBehaviorSanitizer | Passed all 18 simulated groups with leak detection disabled (environment tracing restriction) |
| Socket integration suite | Python syntax verified; execution blocked at setup by AF_UNIX socket creation EPERM; no socket integration tests ran |
| Official Bootlin cross-toolchain | Previously verified against official CI checksum; time64 and big-endian macros confirmed in new build |
| MIPS binary | Compiled/stripped, ELF32 MSB MIPS32 o32 PIE, interpreter /lib/ld-uClibc.so.0, NEEDED libc.so.0 and ld-uClibc.so.1, non-executable stack |
| Archive | Valid tar.gz, 17,317 compressed bytes / 74,239 regular-file bytes; manifest paths, executable permission, and every member's bytes verified |
| MIPS runtime/QEMU | Not run; no MIPS emulator available |
| Actual hardware | User verified wake, corrected HDMI1 and shutdown on earlier version. The adaptive readiness algorithm in 0.1.3 has not been independently verified on hardware. A successful TCP connection is not proof that the projector UI is ready. |

Historical private archive SHA-256 (not the public package):
`21c5ff79c37bd060b1af568cc2642e4f36e8511986940a255c216ec9927094fe`

The virtual-clock tests exercise the actual production C state machine with
mocked syscalls and official BLE AD parser. Historical verification logs are not included in the public distribution.
The previously fixed 60-second delay is now a maximum readiness timeout;
a successful probe sends no payload. The corrected menu navigation and
individual key timing are unchanged. No live Hub or projector was contacted;
the original verification was performed before publication.

## Publication rebuild

The source was sanitized for publication and rebuilt with the exact pinned toolchain.
All compiled executables match the previously delivered binaries byte-for-byte.
All 18 simulation groups passed again. The full socket suite remained blocked at setup (AF_UNIX EPERM); zero cases ran. The v0.1.3 adaptive timing is not separately confirmed on real hardware.
