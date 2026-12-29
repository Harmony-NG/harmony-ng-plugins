# Verification — Steam Machine plugin 0.1.0

| Test | Result |
|---|---|
| Official Harmony-NG source, plugin IPC and lifecycle, WOL protocol, Dropbear build recipe | Inspected at the pinned Git revisions documented in README |
| Original Dropbear 2026.94 source | SHA-256 matched the exact official Harmony-NG build pin |
| Host compiler | Native C99 plugin and tests built with -Wall -Wextra -Werror -Wformat=2 |
| Virtual/mocked I/O tests | 9 groups passed: exact WOL packets, send failure, command/action and input rejection, safe host/port/user and key parsing, atomic pinned host file and bad private-key permissions/symlink refusal, child success/busy/failure/timeout/fork failure |
| ASan and UBSan | All 9 groups passed, leak detection disabled due to environment tracing restrictions |
| Real loopback OpenSSH server | 5 groups passed using native Dropbear 2026.94 built with the same localoptions; Ed25519 host pin and public authentication, actual production launcher and fixed command, unknown and mismatched host keys refused, unauthorized client key refused |
| Real suspend | Not attempted in the test environment; forced benign echo instead, including from=127.0.0.1 restriction |
| MIPS compilation | Both plugin and standalone client compiled and stripped using pinned Bootlin 2026.08-1 toolchain; ELF32 big-endian MIPS32 o32, uClibc loader, time64 macro verified, PIE and nonexecutable stacks |
| MIPS execution | Not run; no MIPS emulator or live Hub access |
| Full Harmony IPC integration | Not run; environment denies AF_UNIX socket creation (EPERM). Production IPC interface inspected in core; real subprocess tested separately |
| Archive | Verified every manifest pathname and byte content, both executables marked executable; 84,332 compressed bytes, 219,262 regular-file bytes |
| Live device test | User verified WOL and passwordless suspend separately before this build; user subsequently confirmed the integrated plugin woke and suspended their Steam Machine; no independent physical test or repeated-cycle test was performed |

Historical private archive SHA-256 (not the public package):
`3f734c1120bff1b111b0923cd948a992fd78ef934415f661132f163f1778ab16`

SSH test server never executed a real suspend or contacted hardware. The
build output includes toolchain/upstream compiler warnings (not errors);
the new plugin itself compiles with warnings treated as errors. All actual
power-state readings are unverified; an SSH disconnect during suspend may
be ambiguous. No Hub or Steam Machine modified by the build environment.

## Publication rebuild

The source was sanitized for publication and rebuilt with the exact pinned toolchain.
All compiled executables match the previously delivered binaries byte-for-byte.
All 9 simulation groups and all 5 loopback SSH integration checks passed again.

## 0.1.1 — redundant flash-write fix

- All 11 simulation groups passed, including unchanged pin inode/timestamps and directory metadata, changed pin, wrong mode, symlink and FIFO replacement.
- All 11 groups also passed with ASan/UBSan (leak detection disabled as before).
- All 5 loopback SSH interoperability checks passed; the temporary server runs a forced harmless echo, never a real suspend.
- Both native MIPS binaries built with the pinned Bootlin toolchain; the Dropbear client is unchanged.
- No real hardware or full AF_UNIX IPC verification for 0.1.1 (local policy returns EPERM). The user confirmed earlier v0.1.0 wake and suspend only.
