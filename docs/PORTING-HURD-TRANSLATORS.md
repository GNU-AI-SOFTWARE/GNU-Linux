# Porting the Hurd translators to Linux kernel modules

| Hurd translator (GNU-AI-SOFTWARE) | Linux module | Node |
|---|---|---|
| `orchestrator-translator` (`/orchestrate`) | `gnuai-orch.ko` | `/dev/gnuai-orch`, `/gnuai/orchestrate` |
| `data-base-translator` (`/db`) | `gnuai-db.ko` + `gnuai-db-daemon` (libpq) | `/dev/gnuai-db`, `/gnuai/db` |
| `neuron-translator` (`/llmN`) | `gnuai-neuron.ko` (+ GPU dma-buf ioctls) | `/dev/gnuai-neuron`, `/gnuai/llmN` |
| `httpfs-translator` (`/api`) | userspace `gnuai-api` (unchanged) behind `gnuai-fs` | `/gnuai/api` |
| translator mounting itself | `gnuai-fs.ko` (register_filesystem, FUSE-like) | `mount -t gnuai` |
| shared node I/O | `gnuai-core.ko` (line channels, kfifo+waitqueue) | — |

## What is kept identical

- The JSON line protocol (one command in, one response out).
- The run state machine (submitted → running → done/failed), the queue
  with priorities, cancel, crash recovery via the db bridge.
- The `.nn` model format and the sigmoid forward pass.

## What changes on Linux

- Translators are no longer `settrans`-mounted: they are misc char
  devices plus one VFS filesystem (`gnuai`), inspired by `fs/fuse`
  (misc device + userspace request queue) but with the engine in
  kernel.
- PostgreSQL access moves to the userspace daemon (libpq); the kernel
  module keeps only the line protocol and counters — the kernel never
  does network I/O.
- GPU offload through dma-buf (PRIME/udmabuf) instead of Hurd store I/O.
