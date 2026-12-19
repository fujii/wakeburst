# wakeburst

A Linux test that finds CPU cores which raise uncorrectable machine check
errors under light, bursty workloads such as audio or video playback.

It was written to track down a Threadripper PRO 5975WX (Zen 3) that panicked
every few hours while playing YouTube or sitting in a video call, but passed
every conventional stress test. With wakeburst, the bad cores failed within
seconds to minutes, and all other cores passed.

> **Warning:** on an affected CPU this program is *expected* to crash the
> machine (kernel panic or an immediate reset). Save your work, and do not run
> it on a machine that others depend on.

## The error it reproduces

On Zen 3, the symptom is a fatal machine check in the instruction fetch unit:

```
mce: [Hardware Error]: CPU 7: Machine Check Exception: 4 Bank 1: bc800800060c0859
mce: [Hardware Error]: Machine check: Uncorrected unrecoverable error in kernel context
Kernel panic - not syncing: Fatal local machine check
```

`bc800800060c0859` decodes to *Instruction Fetch Unit, L2 Cache Response
Poison Error* (the core consumed poisoned data). The same core may also report
a recoverable error in the load/store unit, after which Linux kills the
process that touched the data with `SIGBUS`:

```
[Hardware Error]: CPU:6 (19:8:2) MC0_STATUS[-|UE|MiscV|AddrV|-|-|-|-|Poison|-]: 0xbc00080001010135
Memory failure: 0x54ad5c: Sending SIGBUS to pipewire-pulse:20322 due to hardware memory corruption
```

Typical traits:

- It always happens on the same one or two cores (check the `CPU` / `APIC`
  numbers in your logs).
- It happens at light load (media playback, idle desktop), not under full load.
- ECC memory reports no errors, and memtest, stress-ng and Prime95 pass.

Many users hit the same status value on Ryzen 5000 desktops; see
[kernel bugzilla 212087](https://bugzilla.kernel.org/show_bug.cgi?id=212087),
where the original reporter fixed it by replacing the CPU.

## How it works

Each wakeburst thread is pinned to one CPU and loops:

1. Sleep for a random 50–2000 µs (the core goes idle).
2. Wake up and, for a random 20–1500 µs, call randomly chosen functions from
   about 2.5 MiB of generated straight-line code (larger than the 512 KiB L2),
   each reading a random chunk of a 4 MiB data buffer.

That is roughly 560 wake-ups per second per core, with instruction and data
fills streaming through L2 right after each wake-up. A small fraction of the
calls are checked against precomputed results to catch silent corruption.

## Build

Requires Linux, a C compiler and Python 3.

```sh
make
```

## Usage

Scan every physical core, one at a time (default 300 s per core):

```sh
./scan.sh
./scan.sh -t 120              # 2 minutes per core
./scan.sh -c 6,7 -t 600       # only some CPUs
```

The summary looks like this:

```
Summary:
  cpu 0: PASS
  ...
  cpu 6: FAIL (SIGBUS: hardware memory error)
  cpu 7: FAIL (SIGBUS: hardware memory error)
```

If the machine panicked or reset during the scan, run this after reboot:

```sh
./scan.sh -r
```

It shows which CPU was being tested when the log stopped, and the machine
check records from the previous boot and from firmware (BERT). Also look in
`/var/lib/systemd/pstore/` for the kernel log saved at panic time.

Reading the kernel log needs permission: run as root or join the
`systemd-journal` group. Without it, the scan relies on wakeburst's exit status.

Run `wakeburst` directly for custom tests:

```sh
./wakeburst -c 7 -t 600                  # one CPU, 10 minutes
./wakeburst -c 6,7 -s 50,2000 -b 20,1500 # several CPUs at once, default timing
```

Exit status: 0 = passed, 1 = result mismatch (silent corruption),
135 = killed by SIGBUS after a hardware memory error.

## Example result

Threadripper PRO 5975WX (32 cores), Lenovo ThinkStation P620, BIOS S07KT6FA,
microcode 0x0a00820f, ECC DDR4, Fedora with Linux 7.3:

| CPUs | Result |
|---|---|
| 6 and 7 together | SIGBUS on CPU 7 after about 1 s; in another run, a fatal MCE on CPU 7 within 10 s |
| 7 alone | SIGBUS after about 110 s |
| 6 alone | passed 2 minutes; SIGBUS after about 13 minutes in a longer run |
| 0,1 (same CCD as 6/7) | 5 minutes, no errors |
| 8,9 / 16,17 / 24,25 | 5 minutes each, no errors |
| all 30 other cores at once (6/7 and their SMT siblings offline) | 44 minutes, no errors |

Things that did **not** help on CPU 7:

- Disabling the deepest idle state (`cpupower idle-set -d 2`, i.e. CC6):
  failed after 94 s.
- Capping the clock at 3.6 GHz (no boost): fatal MCE after 270 s.

Shortly before the replacement, 6 and 7 together still failed (on CPU 6)
after about 340 s.

The vendor then replaced the CPU under warranty. On the new CPU (same
model, same BIOS and microcode):

| CPUs | Result |
|---|---|
| 6 and 7 together | 20 minutes, no errors |
| all 32 physical cores at once | 20 minutes, no errors |

There have been no machine checks, SIGBUS crashes or panics in normal
use in the days since.

When several threads hit the same bad code page, the SIGBUS message may
name a different CPU than the one that raised the machine check. Trust
the `CPU:` field in the kernel's machine check log.

## Workaround

Until the CPU is replaced, take the bad cores and their SMT siblings offline:

```sh
echo 0 | sudo tee /sys/devices/system/cpu/cpu{6,7,38,39}/online
```

Find a core's SMT sibling in
`/sys/devices/system/cpu/cpuN/topology/thread_siblings_list`.

## License

MIT
