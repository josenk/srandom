Introduction
------------
srandom is a Linux kernel module that exposes a `/dev/random`-style character device through the misc interface.  It should compile and install on any Linux 3.17+ kernel.

**Version 3.0.0 is a deterministic (reproducible) PRNG.**  The output stream is a pure function of **(seed, position)**:

  * The default seed is **0**.  There is no automatic seeding and no call to `get_random_bytes()` anywhere in the module.
  * Write a seed (and optionally a start position) to `/dev/srandom` and the device emits that stream from there — exactly the same bytes, every time, on every machine.
  * Rewind with `REWIND`, or jump to any byte offset (expressed in bytes, matching `POSITION` in `/proc/srandom`).

The intended use case is **high-throughput, reproducible random data, that still passes dieharder** for a single user or developer: test harnesses for applications that require random input, simulations, test-vector generation, SSD wipes, and dieharder runs where you want the ability to reproduce a run exactly.  Same seed + same position = same bytes, forever; a failing run can be bisected by recording its seed and position.

> **WARNING: srandom 3.x is deliberately predictable. It is NOT cryptographically secure.**  Anyone who knows the seed and position can exactly reproduce every byte the device emits.  Never point crypto libraries, TLS, SSH host keys, session-token generators, or key derivation at this device (unless you are testing crypto libraries, TLS, SSH host keys, session-token generators, or key derivation).


Compile and installation
------------------------
To build & compile the kernel module.  A pre-req is "kernel-devel".  Use yum or apt to install.

    make

To load the kernel module into the running kernel (temporary).

    make load

To unload the kernel module from the running kernel.

    make unload

To install the kernel module on your system (persistent on reboot).

    make install ; make load

To uninstall the kernel module from your system.

    make uninstall


Kernel Module Signing (Required for Secure Boot)
------------------------------------------------
If your system enforces module signatures, the module must be signed before loading.  The build detects this automatically and signs with keys in `/usr/src/kernel-keys/`; generate keys with `make generate-keys` if none exist.  All signing operations require root (`sudo make`).

Options for Secure Boot systems: import the key to the MOK database (`make mok-import`, then enroll at reboot), import it to the kernel keyring (`make import-key`), or load with enforcement disabled (`sudo sysctl kernel.module_sig_enforce=0`).

If a load fails, check `dmesg | tail -10` for the reason, verify keys with `ls -la /usr/src/kernel-keys/`, or bypass the check with `make force-load`.


Technical Details
-----------------

### PRNG Algorithms

**srandom v3.0.0** uses a combination of fast PRNG algorithms:

- **wyhash64**: Fast 64-bit PRNG using 128-bit multiplication, passes BigCrush tests
- **Xoshiro256++**: State-of-the-art 256-bit state PRNG from prng.di.unimi.it, passes PractRand to 32 TiB and BigCrush
- **LCG Fast**: Linear congruential generator used **exclusively as an internal mixer** — its bits never appear directly in the output stream

There is one shared stream (no per-CPU state), guarded by a single mutex.

### Seed Expansion (ABI)

A 64-bit seed is expanded into the full generator state with **SplitMix64**: four Xoshiro256++ words, then the wyhash64 word, then the LCG word, each drawn from SplitMix64 in that order.  An all-zero Xoshiro256++ state (which would be absorbing) is guarded against.  This expansion is documented ABI: the same seed must produce the same stream on every kernel version.

### Per-Word Generation Formula

Each 64-bit output word is computed as:

```c
m  = lcg_fast()                 /* internal mixer — never in output stream */
x  = xoshiro256pp()             /* primary generator                       */
w  = wyhash64()                 /* secondary generator                     */
out = rotl(x, m & 63) ^ rotl(w, (m >> 32) & 63)
```

Bits 32–37 of the LCG (rather than bits 6–11) are used for the second rotation amount because the upper half of an LCG word has much longer bit-periods than the low half.

### Performance

**Single Shared Stream**: All readers share one stream so that output is a pure function of (seed, position) regardless of which CPU or process reads it.  Generation of one 1 KiB chunk happens under a mutex; `copy_to_user` runs with the lock released.

**Allocation-Free Read Path**: No kernel allocation happens during `sdevice_read`; the 1 KiB stack chunk stays in L1 cache.  Control writes accept at most 128 bytes onto the stack; oversized or malformed writes are rejected with `-EINVAL`.

**Cheap Seeking**: The generators can be fast-forwarded without producing output.  Measured cost is roughly **0.12 s per GiB** of stream skipped (~9 GiB/s), far faster than reading and discarding the same bytes.

**Loud Status**: Seed and position changes are logged to the kernel log, and `/proc/srandom` always shows the current seed, position, and I/O counters.

### Deterministic Control Interface (seed & position)

You control the stream by writing to `/dev/srandom`.  The node mode defaults to `0664` (module parameter `write_mode`; widen with `insmod srandom.ko write_mode=0666`).  Writes of more than 128 bytes are rejected.

**1. Bare number — set the seed, rewind:**

```bash
echo 42 > /dev/srandom               # decimal seed
echo 0xdeadbeefcafe > /dev/srandom   # hex seed (0x prefix required)
```

Values wrap modulo 2^64, so `2^64` and `0` give the same (default) stream.

**2. Text commands — seed and/or position:**

```bash
echo "SEED 42" > /dev/srandom                      # seed, position reset to 0
echo "SEED 42 POSITION:2097152" > /dev/srandom     # seed 42, start at byte 2 MiB
echo "POSITION 2097152" > /dev/srandom             # keep seed, jump to byte 2 MiB
echo "POS=512" > /dev/srandom                      # separator style (whitespace, ':' or '=')
echo "REWIND" > /dev/srandom                       # position 0, same seed
echo "STATUS" > /dev/srandom                       # no-op; see /proc/srandom
```

Syntax is case-insensitive.  **POSITION values are in bytes** so they line up 1:1 with `POSITION` and `Total bytes` in `/proc/srandom` and `srandom status`.  Any byte offset is addressable, down to a single byte (up to 1 TiB).

**3. Raw binary seed — up to 64 bytes:**

```bash
head -c 32 /dev/urandom > /dev/srandom        # 9-64 raw bytes: SplitMix64 fold
printf '\x2a' > /dev/srandom                  # 1-8 raw bytes: little-endian integer
```

Caveat: a raw seed that happens to be *entirely* printable ASCII is parsed as a text command instead.  With random bytes that is vanishingly rare; if it ever matters, use the hex form.

**Reproducibility example:**

```bash
# start from byte 1 MiB of seed-1234's stream and grab 4 KiB
echo "SEED 1234 POSITION:1048576" > /dev/srandom
head -c 4096 /dev/srandom > part.bin

# later: reproduce the exact same 4 KiB from scratch
echo "REWIND" > /dev/srandom
head -c 1048576 /dev/srandom | tail -c 4096 | cmp - part.bin && echo MATCH
```

The `/usr/bin/srandom` helper wraps the common commands:

```bash
srandom seed 42         # set seed
srandom pos 1048576     # position 1 MiB (bytes)
srandom rewind          # position 0
srandom status          # show /proc/srandom (non-invasive: does not advance the stream)
```

All seed and position changes are logged to the kernel log (`dmesg | grep srandom`).


Usage
-----
  * "make load" loads the module into the running kernel and creates /dev/srandom with mode 0664 (owner/group write, others read-only; override with `write_mode` at load time).  "make unload" removes it.
  * "make install" places the module in /usr/lib/modules/.../kernel/drivers/ and a udev rule in /etc/udev/rules.d/.  The module creates its own device, /dev/srandom. 
  * If you deliberately want /dev/urandom hard-linked to /dev/srandom, run "make install-insecure".  This saves a one-time random seed to /etc/srandom.seed (mode 600, re-applied at boot) and hard-links /dev/urandom to /dev/srandom.  **WARNING: everything on this machine that asks for "random" numbers then gets a deliberately reproducible stream.  Never do this on a machine that needs real randomness.**
  * Once loaded, stream state is visible via /proc:
```
# cat /proc/srandom
-----------------------:----------------------
Device                 : /dev/srandom
Module version         : 3.0.0 DETERMINISTIC
SEED                   : 0 (0x0)
POSITION               : 0
Current open count     : 3
Total open count       : 42
Total bytes            : 560
-----------------------:----------------------
Author                 : Jonathan Senkerik
Website                : https://www.jintegrate.co
github                 : https://github.com/josenk/srandom
```
  * Control the stream by writing to /dev/srandom — see the control interface above.
  * To remove the module completely, use "make uninstall" (this also removes /etc/srandom.seed if you used "make install-insecure").  If the module is busy, "make unload" may fail and a reboot is required.  After "make install-insecure", run "sudo /usr/bin/srandom default" to restore /dev/urandom.


Testing & performance
---------------------
A simple dd read from the device shows generator throughput.  Typical result from the author's system; yours will vary.

```
$ dd if=/dev/srandom of=/dev/null bs=64k count=1024k
1048576+0 records in
1048576+0 records out
68719476736 bytes (69 GB, 64 GiB) copied, 20.1764 s, 3.4 GB/s
```

Testing randomness
------------------
The dieharder test suite (http://www.phy.duke.edu/~rgb/General/dieharder.php) is the golden standard of randomness testing.  After installing dieharder:

```
dd if=/dev/srandom | dieharder -g 200 -f - -a
```

NOTE: Being random includes the possibility of a test showing as "WEAK" or "FAILED"...  If there's 0 percent chance a test could fail, that means it's not completely random.  A single "FAILED" or "WEAK" is OK; repeated failures indicate a problem.  Dieharder includes tests that sometimes produces false positives.  A typical run passes every test in the standard battery.


How to manually configure your apps
-----------------------------------
— Java: use the command line argument `-Djava.security.egd=file:///dev/srandom`, or set it as the default in $JAVA_HOME/jre/lib/security/java.security:

    securerandom.source=file:/dev/./srandom

— Apache (/etc/httpd/conf.d/ssl.conf):

    SSLRandomSeed startup file:/dev/srandom 512
    SSLRandomSeed connect file:/dev/srandom 512

— Postfix (/etc/postfix/main.cf):

    tls_random_source = dev:/dev/srandom

— PHP config:

    session.entropy_file = /dev/srandom

— OpenLDAP (/etc/openldap/slapd.conf):

    TLSRandFile /dev/srandom


Using /dev/srandom to wipe all data from your SSD disks.
--------------------------------------------------------
*** This will DESTROY DATA!   Use with caution! ***

*** Replace /dev/sdXX with your disk device you want to wipe.

    dd if=/dev/srandom of=/dev/sdXX bs=64k


Debugging
---------
srandom includes a runtime-configurable debug system.  No recompile is needed — debug output can be enabled and disabled while the module is loaded.  Output is controlled by a bitmask parameter; each bit enables a category of `KERN_DEBUG` messages visible in `dmesg` or `journalctl -k`.

**Be careful enabling some of these DEBUG options as they can produce an enourmous amount of data and will block syslog**

| Bit (hex) | Flag name | Messages enabled |
|-----------|-----------|-----------------|
| `0x01` | `DBG_CONNECTIONS` | `device_open` / `device_release` events with open counts |
| `0x02` | `DBG_READ` | `sdevice_read` entry (requested size) and per-chunk progress |
| `0x04` | `DBG_WRITE` | `sdevice_write` command parsing (raw bytes, detected command type, parse results) |
| `0x08` | `DBG_SEED` | seed set and position/seek events (new seed, old seed, old/new position) |

Combine flags with bitwise OR.  For example, `0x03` enables both connections and read debug.

The `write_mode` module parameter (default `0664` = owner/group rw, others read-only) controls who may write control commands to the device.

### Enable debug at module load time

```bash
sudo insmod ./srandom.ko debug=10        # read + seed/seek debug (0x02 | 0x08)
sudo insmod ./srandom.ko debug=15        # all debug categories
```

Or via modprobe after `make install`:

```bash
echo "options srandom debug=10" | sudo tee /etc/modprobe.d/srandom-debug.conf
sudo modprobe -r srandom && sudo modprobe srandom
```

### Enable or change debug at runtime (no reload needed)

```bash
echo 9 | sudo tee /sys/module/srandom/parameters/debug    # connections + seed/seek
echo 0 | sudo tee /sys/module/srandom/parameters/debug    # disable all
```

### View debug output

```bash
sudo dmesg -w | grep srandom
# or
sudo journalctl -k -f | grep srandom
```


License
-------
Copyright (C) 2019 Jonathan Senkerik

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
