# GNU-Linux — architecture

GNU AI under Linux, in kernel space + userspace, GPU-compatible.
Design derived from the GNU/Hurd translators of the GNU AI project and
from the in-kernel FUSE design (`fs/fuse` in the Linux sources: a misc
device + a request queue to a userspace daemon — we downloaded
`fs/fuse/{dev,file,inode,dir}.c` and the `fuse.h`/`dma-buf.h` headers
as reference).

```
userspace (C23 daemons)                 kernel modules
─────────────────────────               ─────────────────────────────
gnuaictl  ────────────────┐      ┌──►  gnuai-fs.ko      mount -t gnuai
                          │      │     /gnuai/{orchestrate,db,llmN}
gnuai-orch-daemon ────────┼──► /dev/gnuai-orch ◄──┤  gnuai-orch.ko (queue+worker)
gnuai-db-daemon (libpq) ──┼──► /dev/gnuai-db   ◄──┤  gnuai-db.ko   (PG bridge)
gnuai-neuron-daemon ──────┴──► /dev/gnuai-neuron◄──┤  gnuai-neuron.ko (fwd pass)
   │ GPU: /dev/dri/renderD128, dma-buf PRIME fds ──► ioctls LOAD/FORWARD
   └────────────── gnuai-core.ko (line channels) ◄──┘
```

## Protocol

Same line protocol as the Hurd nodes: one JSON command per `write()`,
one JSON response line per `read()` (see
`src/include/gnuai_protocol.h`). The `/gnuai` filesystem nodes forward
to the char devices, so the Hurd scripting interface
(`scripts/gnuai.sh`-style) works unchanged:

```
echo '{"command": "status"}' >> /gnuai/orchestrate
cat /gnuai/orchestrate
```

## GPU path

`gnuai-neuron.ko` imports dma-buf fds (`dma_buf_get` /
`dma_buf_attach` / `dma_buf_map_attachment`) in the
`GNUAI_NEURON_LOAD` / `GNUAI_NEURON_FORWARD` ioctls, so weights and
activations can live in GPU memory (DRM PRIME dumb buffers or
udmabuf). The userspace daemon allocates the buffers on
`/dev/dri/renderD128` and hands the fds over.

## Kernel-team rules applied (from .opencode/agents/kernel-team)

- C23 style, strict `-Wall -Wextra -Werror`; all user lengths validated
  (`check_*` overflow helpers, `copy_from_user` checked).
- No blocking in IRQ context; workqueue dispatch for command handling.
- Idempotent `remove`/exit paths; no leaks on error paths.
- sysfs for fleet control (`/sys/kernel/gnuai/fleet/online`).
- Tests: `tests/run-tests.sh` (userspace protocol) + module build in CI.
