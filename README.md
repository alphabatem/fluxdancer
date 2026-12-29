# Fluxdancer

Fluxdancer is a fork of [Firedancer](https://github.com/firedancer-io/firedancer)
for Solana RPC operators and indexers. It uses the full Firedancer client
to replay the ledger and export account changes and transaction results
directly from the C runtime.

The goal is to keep read replicas near the network tip on modest hardware.
Fluxdancer compares account data during replay, while the previous state
is available. This saves bandwidth on repeated writes and avoids a second
account cache in the exporter. No Agave process or Geyser plugin is required.

```text
Snapshot + network shreds
          |
          v
Fluxdancer replay and execution  -->  local shared-memory journal
                                                 |
                                                 v
                                      reader / publisher  -->  RPC replicas
```

This repository implements the **producer**. A separate reader drains the
journal. Batching, compression, broker delivery and replica storage happen
downstream.

## What the feed carries

- **Account writes.** The [capture code](src/flamenco/diff_stream/fd_diff_capture.c)
  emits changed byte ranges, metadata alone, a deletion or a full image.
  The producer sends the full image for new accounts and when a patch
  would save no space. Patches and metadata records carry a 32-byte
  BLAKE3 digest so a replica can verify its starting state.
- **Transaction results.** A v3 journal carries the original signed Solana
  transaction plus [Protobuf execution metadata](src/flamenco/diff_stream/transaction_result.proto),
  including fees, compute units, logs, inner instructions, balances and
  errors. Failed instructions and fees-only results are included.
- **Forks and blocks.** Bank records identify the snapshot baseline,
  parentage, completion, dead forks and roots. With the v3 feed flag set,
  the producer also emits slot, block and reward records.

For example, changing eight consecutive bytes in an existing 4 KiB account
takes **244 bytes** as a single patch versus **4,216 bytes** for the full
image. Both sizes include the 120-byte journal header and exclude alignment
padding. The patch includes the digest and range encoding.

### Choosing account granularity

The reader selects the mode when it creates the journal.

| Mode | Diff base | Reader behavior |
| --- | --- | --- |
| Intra-slot | Previous write on the same fork | Apply every write in `writeVersion` order. |
| Slot-end | Parent bank state | Keep the last record for each account in the bank and apply it when the bank completes. |

Both modes preserve individual v3 transaction results. Use the ledger transaction
index for block order. A completed bank can still lose its fork. Track bank
identity and ancestry, and follow roots before treating changes as finalized.

## Running a read-only observer

Fluxdancer restores a snapshot, receives and repairs shreds, executes
transactions and tracks forks. Disabling block production removes leader
work while preserving the transaction feed. Leaving the vote account
unset disables voting.

On Linux with GCC 10+ and Make, build the observer from this fork.

```sh
git clone https://github.com/alphabatem/fluxdancer.git
cd fluxdancer
./deps.sh
make -j4 firedancer
```

The binary retains the name `firedancer`. Start with the
[Firedancer setup guide](book/guide/getting-started.md) for identity,
networking, snapshots and host configuration. Merge these settings into
your observer configuration to enable capture.

```toml
[paths]
vote_account = ""

[layout]
enable_block_production = false
enable_failover = false

[capture]
diff_shadow_path = "/dev/shm/fluxdancer-journal"
```

Block production defaults to off and must stay off during capture.
Disabling identity failover is optional for a standalone observer.
An empty `diff_shadow_path` disables capture.

**Start a compatible reader first.** The reader is external to this
repository. It must initialize a fresh, writable
[journal](src/flamenco/diff_stream/fd_diff_shadow.c) with one lane for
replay plus one per executor (`layout.execrp_tile_count`). Four executors
and 64 MiB per lane require 320 MiB plus a 4 KiB header. An empty file
will fail the startup checks.

Seed each replica from the same snapshot bank before applying diffs.
A full lane faults a normal capture session. After a gap or digest
mismatch, restore a matching baseline and replay before serving reads.
Disposable demo journals can drop records on overflow and count the drops.

## Resource and replay changes

- A bounded account index cache and disk-backed rooted accounts reduce
  RAM use. Tune `accounts.index_cache_size_gib` and `accounts.cache_size_gib`
  together. An index cache size of zero keeps the full index in memory.
- Replay starts cold account reads early and batches stake reward reads
  at epoch boundaries. On shared disks, `development.accdb.compaction_interval_ms`
  can space out background writes.
- On a feed-only observer with a disk index, setting
  `tiles.bundle.tip_distribution_program_addr` enables experimental preloading
  of expiring ClaimStatus accounts. Keep bundles disabled. An empty address
  disables preloading. The worker tries up to four accounts every 3 ms while
  caught up in the final 3,200 slots of an epoch. Hints use about 24 MiB of
  snapshot scratch with a 1 GiB index. If the filesystem lacks `RWF_NOWAIT`
  support, normal reads handle the accounts.
- Experimental `layout.mode = "efficient"` lets idle workers sleep and
  batches final account hashes during capture. The fork also changes sBPF
  instruction dispatch to reduce execution overhead.

A four-vCPU, 32 GiB VM has reached mainnet tip in testing. Sustained
throughput depends on block load and storage latency. See the
[replay measurements](https://github.com/alphabatem/fluxdancer/pull/15)
and [epoch read benchmarks](https://github.com/alphabatem/fluxdancer/pull/16)
for the workloads and remaining limitations.

## Test the account codec

The standalone C test needs only a compiler on a little-endian host.
It checks encoding, decoding and applying diffs without a live node.

```sh
src=src/flamenco/diff_stream
mkdir -p build
cc -O3 -std=c11 "$src/fd_diff_stream.c" "$src/test_diff_stream.c" -o build/test_diff_stream
./build/test_diff_stream
```

The [native test suite](src/flamenco/diff_stream/Local.mk) also covers
replay, journal capture and transaction encoding.

## Benchmark compute-heavy replay

The SVM test harness uses file descriptor 123457. If `ulimit -Sn` is
123457 or lower, run `ulimit -Sn 131072` before the benchmark.

```sh
make -j4 MACHINE=native BUILDDIR=peak bench_diff_peak
for calls in 2650 3000 3500 3540; do
  build/peak/unit-test/bench_diff_peak --calls "$calls"
done
build/peak/unit-test/bench_diff_peak --txns 900 --calls 3451
build/peak/unit-test/bench_diff_peak --txns 900 --calls 3451 --signer-cache
build/peak/unit-test/bench_diff_peak --txns 2277 --transfers 1497 --calls 3357 --signer-cache
```

Each run verifies and executes one signed bank against warm accounts.
`--txns` defaults to 600 and supports up to 2,304 transactions. The total
includes `--transfers` system transfers, each with a distinct sender and
recipient. The remaining transactions each write a byte to a buffer and
share the sBPF calls evenly. Allow one to six calls per buffer write on
average and at least one buffer write per bank.

The last example combines 780 buffer writes with 1,497 transfers. It
checks that the temporary v3 journal contains 6,833 records and verifies
both balances for each transfer outside the timed region.

Verification uses the replay verifier and its native group size. The fixture
reuses eight signers for the buffer writes, so the signer cache is off by
default. Use `--signer-cache` to measure reuse and compare `signer_hits`.
Compare thread CPU time on the same core. The test excludes shred ingestion, parallel
dispatch, disk reads, bank finalization and RabbitMQ.

## Upstream and license

Fluxdancer builds on [Firedancer](https://docs.firedancer.io/).
See [LICENSE](LICENSE) for Apache 2.0 terms and [NOTICE](NOTICE) for
attribution. Bundled third-party libraries retain their own licenses.
