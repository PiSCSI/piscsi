# E-mu Ultra hardware validation

## Hardware environment

| Item | Configuration |
|---|---|
| Sampler | E-mu e-Synth Ultra rack, EOS 4.70 |
| CPU memory | 16 MB CPU DRAM (Micron), upgraded from 8 MB; 4 MB CPU Flash |
| Sample memory | 128 MB installed (2 × 64 MB) |
| Sound ROM | Beat Garden v3.7 32 MB and EROM v1.2 16 MB (not writable sample Flash) |
| Expansion | RFX-32 |
| Internal storage | 80 GB SATA HDD via IDE-to-SATA adapter; Gotek floppy emulator |
| Physical targets | IBM DORS-32160 ID 0; Plextor PX-W124TS firmware 1.07 ID 4 |
| Emulator | Raspberry Pi 4 Model B, RaSCSI Reloaded v2.6d, FULLSPEC, PiSCSI 26.08.01 |
| OS/build | Debian 13 aarch64, GCC 14.2.0, Meson 1.7.0 release, C++20, -O3 -DNDEBUG |
| Virtual targets | D1 IBM-profile FAT32 SCHD; D2 native E-mu SCHD; D3 FAT16 SCHD; D5 read-only SCCD |
| IDs reserved by the target backend | 0, 4, 6 |

The supplied CPU and sample memory, sound ROM, expansion, and internal storage inventory is operator-reported. The validation records confirm the sampler model and EOS version. The optional hardware inventory and ROM enable state were not independently verified for every trial.

## Bus configurations

### Target mode: mixed physical and virtual devices

```mermaid
flowchart TD
    A["e-Synth Ultra · initiator 7"] --- B
    subgraph E["External enclosure — ON"]
        B["IBM DORS-32160 · target 0"] --- C["Plextor PX-W124TS · target 4"]
    end
    C --- D["PiSCSI · piscsi · targets 1, 2, 3, 5"]
    classDef active fill:#e8f1f8,stroke:#52728c,color:#18354a
    class A,D active
```

### Target mode: virtual devices only

```mermaid
flowchart TD
    A["e-Synth Ultra · initiator 7"] --- B["External enclosure — OFF · remains connected"]
    B --- C["PiSCSI · piscsi · targets 1, 2, 3, 5"]
    classDef inactive fill:#eeeeee,stroke:#888888,color:#555555,stroke-dasharray: 5 4
    class B inactive
```

The tested enclosure can remain connected and powered off. This is a result for this particular bus and termination arrangement, not a general guarantee for unpowered SCSI devices.

### Initiator mode: physical CD acquisition

```mermaid
flowchart TD
    A["e-Synth Ultra — OFF · remains connected"] --- B
    subgraph E["External enclosure — ON"]
        B["IBM HDD · ID 0 · not accessed"] --- C["Plextor · target 4:0"]
    end
    C --- D["PiSCSI · scsidump · initiator 7 · target service stopped"]
    classDef inactive fill:#eeeeee,stroke:#888888,color:#555555,stroke-dasharray: 5 4
    class A,B inactive
```

The lines represent physical bus connectivity, not a sequence of commands. The sampler is off and the target backend stopped before `scsidump` takes exclusive GPIO access. The termination arrangement was unchanged during testing. Endpoint termination settings were not independently verified in the accepted evidence.

## Target-mode functional checks

Use disposable writable images and a read-only CD image; preserve production images and configuration. Tests 1–26 were performed with the enclosure connected but off; the Pi remained running during sampler restart. Tests 27–29 exercised manual mounting and full-chain discovery. The table records the observations as logged during the trials. Entries marked pending were resolved by later checks in the table. All 29 accepted results matched Step 4.4 functional outcomes.

| Test | Recorded operation and observation | Result |
|---:|---|---|
| 1 | Operator confirmed expected drives present and responsive. No new journal entries following four startup warnings. | PASS |
| 2 | Operator confirmed D2 Default Folder, banks including EROM V1.6 and normal responsiveness. No new journal entries or active throttling. | PASS |
| 3 | D2 EROM V1.6 (15.9 MB) loaded without errors, normal perceived speed and playback per operator. No quantitative timing. No new journal messages or active throttle flags. Peak sampled through Test 3 was 62.322 C. | PASS |
| 4 | Operator confirmed D3 FAT16 Default Folder and banks including EROM V1.5 visible and responsive. No new journal entries, restarts or active throttle flags. | PASS |
| 5 | D3 FAT16 EROM V1.5 (15.9 MB) loaded without errors. Operator reported normal speed and playback. Untimed. No new journal entries, restarts or active throttle flags. Peak sampled through Test 5 was 62.809 C. | PASS |
| 6 | Operator confirmed D1 FAT32 F000 and existing banks including B000 EROM V1.2 visible and responsive. No new journal entries, restarts or active throttle flags. | PASS |
| 7 | D1/F000/B000 EROM V1.2 (15.9 MB) loaded without errors. Operator confirmed normal playback and perceived speed comparable to D2 and D3. Untimed. No new journal entries, restarts or active throttle flags. | PASS |
| 8 | Operator confirmed responsive D5 virtual CD-ROM directory and all banks present including B00 Ultra E-Synth. No new journal entries, restarts or active throttle flags. | PASS |
| 9 | Operator confirmed B00 Ultra E-Synth loaded from D5 without errors and played normally. Candidate confirmed disposable ISO still mounted read-only. No new journal entries, restarts or active throttling. | PASS |
| 10 | EOS D5 retained, 0.0 MB capacity and used, FS ???. Candidate confirmed NO MEDIUM, SCHDs intact. | PASS |
| 11 | EOS D5 Info reported 1010.0 MB capacity, 635.0 MB used and FS EMU after ISO reinsertion. No new journal entries since INSERT, restarts or active throttling. | PASS |
| 12 | B00 Ultra E-Synth reloaded from D5 without errors, playback normal, bank remains loaded. No new warnings, suppression or active throttling. D2 disposable identity and production isolation checked before Test 13. Empty slot confirmation pending. | PASS |
| 13 | Operator confirmed D2 unlocked, F000/B005 empty and Ultra E-Synth loaded, then saved the 906 KB bank there without errors. No journal entries in the save interval. Read-back pending Test 14. | PASS |
| 14 | Operator confirmed D2/F000/B005 Ultra E-Synth reloaded without errors and played normally. No new journal messages, restarts or active throttling. | PASS |
| 15 | D2 unlocked, B006 confirmed empty. Operator saved EROM V1.2 15.9 MB to D2/F000/B006 without errors. Normal perceived speed and responsiveness, untimed. No candidate or journald entries during save interval. Test 16 read-back pending. | PASS |
| 16 | Operator confirmed EROM V1.2 reloaded from D2/F000/B006 without errors, normal perceived speed and playback. Untimed. No new journal messages, active throttling or restarts. D3 disposable inode and production isolation verified before Test 17. | PASS |
| 17 | D3 unlocked and F000/B004 confirmed empty before save. Operator reported EROM V1.2 (15.9 MB) saved without errors, normal perceived speed and responsiveness. Untimed. No journal entries during save interval, restarts or active throttling. Read-back pending. | PASS |
| 18 | Operator confirmed EROM V1.2 reloaded from D3/F000/B004 without errors, normal perceived speed and playback. Untimed. No new journal entries, restarts or active throttling. D1 disposable inode and production isolation verified before Test 19. | PASS |
| 19 | D1 unlocked and F000/B002 verified empty before save. Operator confirmed EROM V1.2 (15.9 MB) saved without errors with normal perceived speed and responsiveness. Untimed. No journal entries in save interval, restarts or active throttling. Read-back pending. | PASS |
| 20 | D1/F000/B002 EROM V1.2 reloaded without errors. Operator reported normal speed and playback. Untimed. No new journal entries, restarts or active throttling. All four disposable attachments present before restart. | PASS |
| 21 | Operator confirmed D1, D2, D3, D5 and D8–D11 present and responsive after sampler restart without manual Mount. No new entries after the four expected restart warnings. | PASS |
| 22 | Operator confirmed D2/F000 B005 Ultra E-Synth and B006 EROM V1.2 both present after restart, directory responsive. No loads yet. No new journal entries, restarts or active throttling. | PASS |
| 23 | Operator confirmed D2/F000/B005 Ultra E-Synth loaded after sampler restart without errors and played normally. Extra B000 read recorded separately. No new journal entries, restarts or active throttling. | PASS |
| 24 | Operator confirmed D2/F000/B006 EROM V1.2 loaded after restart without errors, normal perceived speed and playback. Untimed. No new journal entries, restarts or active throttling. | PASS |
| 25 | Operator confirmed D3/F000/B004 EROM V1.2 loaded after restart without errors, normal perceived speed and playback. Untimed. No new journal entries, restarts or active throttling. | PASS |
| 26 | Operator confirmed D1/F000/B002 EROM V1.2 reloaded without errors, normal perceived speed and playback. Untimed. Enclosure OFF, no manual Mount. | PASS |
| 27 | Single manual Mount with enclosure off. D1–D3, D5 and D8–D11 responsive. D0 and D4 absent. | PASS |
| 28 | Enclosure powered on while sampler off. Normal startup and automatic discovery. D0–D5 and D8–D11 recognised. D6 absent, D7 initiator. | PASS |
| 29 | One full-chain manual Mount. Expected drives remained responsive. Physical D4 empty, virtual D5 media present. | PASS |

An extra D2 B000 read before test 23 is excluded from the paired count. Playback and persistence across sampler restart do not prove byte-level equality. Known 0x46 warnings occurred at startup/mount.

## Initiator-mode procedure and results

With the sampler off, enclosure on, and target service stopped, verify exclusive GPIO access and candidate executable identity. Use a fresh isolated destination for the one-shot run. For recovery, preserve the interrupted image, verify its prefix against the reference and resume on a separate copy at the exact sector offset. Do not deliberately interrupt power to reproduce the historical reboot. Require terminal progress, exact byte extent, empty stderr and matching full SHA-256. Restore production only after GPIO release and offline integrity checks.

## Validation summary

| Area | Result |
|---|---|
| EOS target-mode functional checks | 29/29 passed, matching Step 4.4 |
| Existing unit suite | 318/318 on each of two shuffled runs |
| External GPIO simulations | 108 receive and 36 send cases per build, matching recorded traces (logger timestamps excluded for send) |
| Physical CD acquisition from LBA 0 | 330,541 × 2,048-byte sectors; 18m 06s; full reference hash match |
| Interrupted acquisition | Retained 79,360-sector prefix matched reference; resumed at LBA 79,360 and completed with matching hash |
| Production restoration | Four image hashes and six installed file hashes matched; original services restored |

The uninterrupted acquisition is the primary Candidate B throughput baseline (about 608 KiB/s, or 4.06× effective CD read speed). The resumed acquisition is recovery evidence, not a comparative speed benchmark. The limited A/B timing pilot showed no apparent regression; comprehensive performance qualification was not performed.

The CD images matched the reference logical-sector SHA-256 `ab58ffeaa1b9b1acf0656cb5c1266678b430a0a78ec1329c73309939ebd3e5e0`. Image payloads are not distributed.

## Candidate identity and local validation

Hardware-tested source: `61f42df63295ba4a9b791504a715500b0bf2890d` plus Step 5.2 patch (SHA-256 `36a7949a7ea2be412df279ec66767b6a1b0bb819dfcabf30c9a474074734aef2`).

- `piscsi`: `da3c37d8861cea1583fb1ff86d69933a1e4b3f041d3e962bbbff98c1b5f67aee`
- `scsidump`: `151919f99d0ef3decf7c07f488efebc255d15cd8d234d2b1be033ab3a9d957de`

- `git diff --check` passed against upstream `develop` and in the worktree.
- The two affected translation units were rebuilt from the branch, then linked with the preserved unchanged Candidate B test objects in a private directory. All 318 existing tests passed on each of shuffle seeds 6142 and 29051. The first sandbox run encountered host-network test restrictions. Both complete reruns as an unprivileged user on the host passed.

## Known limitations

- The initial unexpected Pi reboot remains unexplained; the successful resume does not establish recovery from every failure.
- Native saved-bank byte variation occurred on both builds. Cause, harmlessness and wire-to-storage integrity remain unresolved; no candidate-specific regression was demonstrated.
- Pre-existing unsupported GET CONFIGURATION (`0x46`) warnings occur during EOS boot-time device mounting and subsequent manual mount operations, without observed functional failure. A temporary-backend shutdown stall also remains documented.
- The inherited `scsidump` entry point discards the returned `DumpRestore` failure status. Acquisition acceptance therefore required exact extent, terminal progress, empty stderr and matching digest, not exit status alone.
- No paired Candidate A CD throughput baseline, comprehensive load/save benchmark, physical HDD acquisition/restore qualification, raw CD track/subchannel validation or broader hardware compatibility claim.
- Pi Zero 2 W compatibility and Akai decoding are separate investigations.

Hardware evidence applies to the exact tested Candidate B tree. The only subsequent source changes are three trailing-whitespace removals on blank lines.

## Evidence provenance

Summarised from the Step 5.2 final RC review, Step 5.3.3 and 5.3.4 reports, CD-130 recovery and OneShot reports, and the local PR preparation draft. Raw logs and copyrighted media images are retained privately. Reported hardware outcomes were not independently rerun for this document.
