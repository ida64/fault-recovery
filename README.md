# Fault recovery by hypervisor rollback

When a kernel driver crashes halfway through a call, it leaves locks held, lists half
linked and memory leaked. This project treats the call as a transaction instead. The
hypervisor takes a snapshot when the call starts. If the kernel oopses before the call
returns, the hypervisor puts everything back and the caller gets `-EIO`, as if the call had
simply failed.

It runs on Apple Silicon with Hypervisor.framework.

## How it works

1. **Enter.** A hypercall at the start of the handler saves the CPU state and write-protects
   guest RAM.
2. **Run.** The first write to each page traps to the hypervisor, which saves the old
   contents in an undo log and lets the write through.
3. **Commit.** If the handler returns, the log is dropped.
4. **Roll back.** If the kernel oopses, a die notifier makes a hypercall. The hypervisor
   restores the pages and CPU state and resumes the guest in a small trampoline, which
   flushes the TLB and returns `-EIO`.

```mermaid
flowchart TD
    call["Guest: program calls the driver"] --> enter["Guest: ENTER hypercall"]
    enter --> snap["VMM: stop the other core, save CPU and interrupt state,<br/>write-protect RAM, let the other core run again"]
    snap --> run["Guest: driver handler runs"]

    run -- "first write to a page" --> log["VMM: copy the old page to the undo log,<br/>allow the write"]
    log --> run
    run -- "disk or network request" --> hold["VMM: hold the request"]
    hold --> run

    run -- "handler returns" --> commit["VMM: drop the undo log, lift the protection,<br/>send the held requests"]
    commit --> ok["Guest: caller gets the handler's result"]

    run -- "kernel oopses" --> died["Guest: die notifier makes the DIED hypercall"]
    died --> back["VMM: stop the other core, restore pages, CPU and<br/>interrupt state, discard the held requests"]
    back --> tramp["Guest: trampoline flushes the TLB,<br/>then the other core runs again"]
    tramp --> eio["Guest: caller gets -EIO"]
```

As a check, guest RAM is hashed at entry and again after every rollback.

## What is here

| Directory | Contents |
|---|---|
| `toy-guest/` | The mechanism on its own: a bare-metal guest with four small services, each crashed in five ways |
| `linux-guest/` | The same idea under Linux 6.18: a deliberately buggy driver, a VMM that boots the kernel, and a tool that runs random crash trials |

## Running it

You need the Xcode command line tools and `ld.lld` (`brew install lld`). `linux-guest` also
needs Docker, to build the kernels.

```sh
make -C toy-guest run         # the bare-metal version

cd linux-guest
make test                     # five driver bugs, with and without rollback
make campaign                 # random crashes under every setup, 20 trials each
make control                  # the same trials without a crash
./campaign.py --help          # number of trials, setups, switching the fixes off
```

`make campaign` writes its results to `linux-guest/build/campaign/`. Each row of
`results.csv` includes the command that replays that trial.

## Results

Each trial boots a fresh VM, crashes a driver call at a random instruction, then checks the
driver's state, the kernel log, a background load on the second core, the disk and the
network. The setups switch on interrupts during the call (irqs), a second core (smp), a disk
and a network card.

The first version restored RAM and the crashed core only. That was enough on one core with no
I/O, and failed almost everywhere else. Two changes fixed it:

- **Rewind:** snapshot and restore every core and the interrupt controller, not just the core
  that crashed.
- **Hold:** keep disk and network requests in the hypervisor until commit.

Trials recovered out of 30, with the same seeds in every column:

| Setup | Neither | Rewind only | Hold only | Both |
|---|---|---|---|---|
| base | 30 | 30 | 30 | 30 |
| irqs | 30 | 30 | 30 | 30 |
| smp | 0 | 30 | 0 | 30 |
| disk | 25 | 25 | 30 | 30 |
| net | 9 | 9 | 30 | 30 |
| smp + irqs | 0 | 30 | 0 | 30 |
| smp + disk | 1 | 25 | 2 | 30 |
| smp + net | 0 | 11 | 0 | 30 |
| all | 0 | 17 | 1 | 30 |

With both changes, another 1,710 trials on different seeds also all recovered. So did 180
control trials with no crash, which shows that the failures above came from rolling back and
not from the test setup.

### Why the first version failed

Restoring RAM alone leaves everything else in the present:

- **The second core** kept its registers while its memory went back in time. If it was only
  computing, it lost updates. If it was doing I/O, the kernel usually panicked or hung.
- **Interrupts** already acknowledged during the call were forgotten. With the cores rewound
  but not the interrupt controller, 23 of 240 trials hung.
- **Disk writes and packets** had already left the machine, so the disk and the network peer
  disagreed with the driver.

### Cost

Snapshot, commit and rollback each take roughly 60 to 170 microseconds (medians per setup),
for calls that dirty about 14 to 54 pages. This leaves out hashing RAM, which is only there
as a check.

## Limits

- A handler must not sleep, or wait for its own I/O: requests are not sent until commit.
- Only one transaction can be open at a time.
- Only an oops triggers a rollback. A direct `panic()` or a hang inside the call does not.
- A rollback also undoes what the other core did during the call. That core then does the
  work again.
- While a call is running, disk and network requests from other programs wait too.
- Console output is not held back, so crash messages stay visible.
- Holding I/O works because the devices are emulated. Hardware passed through to the guest
  would bypass it.
- The trials cover five small driver operations and at most two cores. They are evidence
  that the approach works, not proof that it always will.

## Prior art

None of the main ideas here are new. This project combines them in a small form that is easy
to break and measure.

**Treating a kernel call as a transaction**

- [Fine-Grained Fault Tolerance](https://pages.cs.wisc.edu/~swift/papers/asplos13_fgft.pdf)
  (Kadav et al., ASPLOS 2013) is the closest match. It runs a single driver entry point as a
  transaction and rolls back if the driver fails. It isolates the driver code inside the
  kernel instead of using a hypervisor. It also saves and restores the state of the device
  itself, which this project does not attempt.
- [Recovery Domains](https://dl.acm.org/doi/10.1145/1508284.1508251) (Lenharth et al., ASPLOS
  2009) organizes the Linux kernel around requests and tracks dependencies between them at
  run time. This project does no tracking: it rewinds the whole machine, including work that
  had nothing to do with the crash.
- [VINO](https://www.usenix.org/legacy/publications/library/proceedings/osdi96/seltzer.html)
  (Seltzer et al., OSDI 1996) ran kernel extensions with software fault isolation and a
  lightweight transaction system.

**Surviving driver failures by restarting the driver**

- [Nooks](https://pages.cs.wisc.edu/~swift/papers/nooks-sosp.pdf) (Swift et al., SOSP 2003)
  isolates drivers in protection domains inside the kernel and cleans up after them.
- [Shadow drivers](https://www.usenix.org/legacy/publications/library/proceedings/osdi04/tech/swift.html)
  (Swift et al., OSDI 2004) stand in for a failed driver while it recovers, so that
  applications keep working.

**Turning a crash into an ordinary error**

- [ASSURE](https://www.cs.columbia.edu/~nieh/pubs/asplos2009_assure.pdf) (Sidiroglou et al.,
  ASPLOS 2009) does for server applications what returning `-EIO` does here: it rolls back to
  a "rescue point" and makes the program take its existing error path.

**Virtual machine checkpoints and holding output**

- [Remus](https://www.usenix.org/legacy/event/nsdi08/tech/full_papers/cully/cully_html/index.html)
  (Cully et al., NSDI 2008) checkpoints a running VM as often as every 25 ms to survive the
  loss of its host. It holds network output until the checkpoint is safe, which is the same
  rule as holding I/O until commit.
- The rule itself is older. It is known as the output commit problem, and is covered in
  [A Survey of Rollback-Recovery Protocols](https://www.cs.utexas.edu/~lorenzo/papers/SurveyFinal.pdf)
  (Elnozahy et al., ACM Computing Surveys 2002).
- [Agamotto](https://www.usenix.org/conference/usenixsecurity20/presentation/song) (Song et
  al., USENIX Security 2020) uses lightweight VM checkpoints on Linux drivers too, but to
  speed up fuzzing, not to recover.

## License

[GPL-2.0-only](LICENSE), the same as the Linux kernel.
