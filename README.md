# GNU-Linux

GNU AI on Linux: **kernel modules** to use GNU AI from userspace, and
**GPU-compatible**, derived from the GNU/Hurd translators of the
[GNU-AI-SOFTWARE](https://github.com/GNU-AI-SOFTWARE) project.

- Branch: `feat/linux-kernel-translators`
- Modules: `gnuai-core` (line channels), `gnuai-neuron` (sigmoid
  forward + dma-buf/GPU), `gnuai-orch` (run queue + fleet),
  `gnuai-db` (PostgreSQL bridge), `gnuai-fs` ("translator" filesystem
  in the style of FUSE: `mount -t gnuai none /gnuai`)
- Userspace (C23): `gnuaictl`, `gnuai-*-daemon`
- Docs: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
  [docs/PORTING-HURD-TRANSLATORS.md](docs/PORTING-HURD-TRANSLATORS.md)
- Downloaded kernel reference: shallow clone of torvalds/linux +
  `fs/fuse/*`, `include/linux/fuse.h`, `dma-buf.h` (see
  `../linux-src/ref`)

## Build & test (Debian 13 host, kernel 6.12 tested)

One-time prerequisites: `sudo apt-get install -y --no-install-recommends
linux-headers-$(uname -r) flex bison libelf-dev dwarves postgresql-17
libpq-dev`.

```sh
git submodule update --init --recursive   # the 7 Hurd translator repos
make            # 5 .ko modules (KDIR=/lib/modules/$(uname -r)/build) + userspace C23
sudo sh tests/run-tests.sh                # ALL TESTS OK : build + protocol + live smoke
```

The live smoke loads the modules, queries `/dev/gnuai-*`, mounts
`gnuai`, then unloads. Manually:

```sh
for m in gnuai-core/gnuai_core gnuai-neuron/gnuai_neuron gnuai-orch/gnuai_orch \
         gnuai-db/gnuai_db gnuai-fs/gnuai_fs; do sudo insmod src/$m.ko; done
sudo mount -t gnuai none /gnuai
./src/user/gnuaictl /gnuai/orchestrate '{"command": "status"}'
./src/user/gnuaictl /gnuai/llm1 '2,2'            # topologie (Q16.16, pas de FPU en kernel)
./src/user/gnuaictl /gnuai/llm1 'input 1.0,0.5'  # forward pass
# clean unload:
sudo umount /gnuai
for m in gnuai_fs gnuai_db gnuai_orch gnuai_neuron gnuai_core; do sudo rmmod $m; done
```

GPU path: `GNUAI_NEURON_LOAD` / `GNUAI_NEURON_FORWARD` ioctls on
`/dev/gnuai-neuron` — weights in dma-buf (DRM PRIME) or udmabuf for
tests. The network runs in fixed-point Q16.16 (the kernel forbids
floating point).

## Testing the 7 Hurd translators on the host

```sh
export GNUAI_ROOT=/home/claire/GNU-AI   # required by the cross-repo e2e tests
cd $GNUAI_ROOT/<repo> && ./autogen.sh && ./configure && make -j4 && make check
# Results: neuron 6/6, inference 19/19, data-base 7 PASS/0 FAIL,
#          orchestrator all PASS, httpfs 12/12
```

Pitfalls: clean up ghost processes/clusters (ports 18097, 5499,
`/tmp/tmp.*/cluster`) between two runs; do not run `make check` of
two repos at the same time.

License: GPL-3.0-or-later — © 2026 Claire Marie Coralie Énée

## User access (tested on a Debian host)

The `/dev/gnuai-*` devices are `root:gnuai 0660` (udev rule
`udev/99-gnuai.rules`). Users `claire`, `marie`, `coralie`
(group `gnuai`) can use `gnuaictl` directly; a user outside the group
gets `Permission denied`. The `gnuai` filesystem is **not** mountable in
an unprivileged user namespace: `gnuai_fs` deliberately does not set
`FS_USERNS_MOUNT` (an unprivileged userns must not reach the
`/dev/gnuai-*` backends), so mounting needs `CAP_SYS_ADMIN`:
`sudo mount -t gnuai none /gnuai`.

## Running inference on the host (equivalent of launch_inference.py)

```sh
# the "node" stack in peer pairs + disposable PG cluster, then the client:
sh /home/claire/GNU-AI/inference-translator/hurd-vm/launch_inference_host.sh --batch - <<'CMDS'
/status
/reply Donne trois conseils pour rester en bonne santé
/quit
CMDS
# interactive: without --batch ; with INFERENCE_TRAINING=<cache.ndjson> for /reply
```

## Training GNU AI on the host with HuggingFace data

```sh
# 1. ingest hf-data/ (849 MB: ndjson/jsonl/json/parquet) into /db:
#    disposable PG cluster + db-translator, one training_data row per record
#    (sha256 checksum, automatic deduplication)
# 2. train (the vectorized cache comes from the same HF data):
cd /home/claire/GNU-AI/inference-translator
python3 scripts/train-from-db.py --cache /home/claire/GNU-AI/hf-data/training-cache.ndjson \
    --topology 10,20,5 --epochs 3 --max-records 3000 --out /tmp/gnuai-hf-model.nn --check
# 3. load the model into the neuron (kernel module, text command):
sudo src/user/gnuaictl /dev/gnuai-neuron 'load /tmp/gnuai-hf-model.nn'
sudo src/user/gnuaictl /dev/gnuai-neuron 'input 1.0,0.5,0.2,0.0,0.0,0.0,0.0,0.0,0.0,0.0'
#    -> {"ok": true, "outputs": 5}
```

Observed result on the host (kernel 6.12.122): **662 384 rows**
`training_data` bulk-ingested (COPY, 910 MB, 8 HF sources, sha256
deduplication), **283 464 pairs** vectorized, two `.nn` v5 models (10,20,5,
300 weights) trained — 100k pairs × 2 epochs (mse 0.0224 → 0.0214,
`/tmp/gnuai-hf-full.nn`) and all 283 464 pairs × 1 epoch
(mse 0.065, `/tmp/gnuai-hf-all.nn`) — loaded into `gnuai-neuron`
(`load` → `loaded: 1`, forward → `outputs: 5`), `/reply` anchored on the HF cache.

## Repository layout

```
├── src/        translator / module source (C)
├── tests/      test suite + security tests (run: make check)
├── docs/       guides and specs
├── scripts/    helper scripts (install, deploy, ingest, VM)
├── models/     trained model snapshots (where present)
├── autogen.sh / configure.ac / Makefile.am   autotools build
└── README.md SPEC.md PLAN.md CHANGELOG.md    project docs
```
