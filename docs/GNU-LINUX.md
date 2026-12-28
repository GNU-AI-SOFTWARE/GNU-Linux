# GNU AI on Linux — Complete guide

SPDX-License-Identifier: GPL-3.0-or-later

This document describes how to build, load and use the GNU AI kernel
modules on Linux (host `gnu-ai`, kernel 6.12), load a `.nn` model
into the neuron, and query the system.

## Architecture

```
┌─────────────────────────────────────────────────────────┐
│  User space                                              │
│  gnuaictl  ─────┐                                        │
│  inference CLI  ─┼──► /dev/gnuai-neuron ─┐              │
│  launch_host.sh ─┘                       │              │
│                    /dev/gnuai-db ────────┼──► PG      │
│                    /dev/gnuai-orch ──────┘              │
│                    /dev/gnuai-fs  (mount -t gnuai)      │
└─────────────────────────────────────────────────────────┘
┌─────────────────────────────────────────────────────────┐
│  Kernel modules                                          │
│  gnuai_core.ko   — channels, common bus                 │
│  gnuai_neuron.ko — /dev/gnuai-neuron (.nn v5 network)    │
│  gnuai_db.ko     — /dev/gnuai-db (PostgreSQL bridge)    │
│  gnuai_orch.ko   — /dev/gnuai-orch (neuron fleet)       │
│  gnuai_fs.ko     — gnuai filesystem (mount /gnuai)      │
└─────────────────────────────────────────────────────────┘
```

## 1. Build the modules

```sh
cd ~/GNU-AI/GNU-Linux/src/gnuai-core && make
cd ../gnuai-neuron && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers
cd ../gnuai-db     && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers
# gnuai-orch and gnuai-fs: same
```

Prerequisite: `linux-headers-$(uname -r)` installed.

## 2. Load the modules (root)

```sh
sudo insmod src/gnuai-core/gnuai_core.ko
sudo insmod src/gnuai-neuron/gnuai_neuron.ko
# → creates /dev/gnuai-neuron (crw-rw---- root:gnuai)
```

Check:

```sh
lsmod | grep gnuai
ls -la /dev/gnuai-*
```

## 3. Load a .nn model into the neuron

```sh
# The model (v5, topology 10,20,5):
echo "load /home/claire/GNU-AI/model-hf-v2.nn" | sudo tee /dev/gnuai-neuron
# → {"ok": true, "loaded": true}

# Check:
echo "status" | sudo tee /dev/gnuai-neuron > /dev/null && cat /dev/gnuai-neuron
# → {"layers": 3, "neurons": 5, "loaded": 1, "input": 10}
```

## 4. Inference (write a vector, read the output)

```sh
echo "input 0.5,0.5,0.5,0.5,0.5,0.5,0.5,0.5,0.5,0.5" | sudo tee /dev/gnuai-neuron > /dev/null
cat /dev/gnuai-neuron
# → {"ok": true, "outputs": 5}
#   Output:  [0]: 0.06138
#            [1]: 0.04278
#            [2]: 0.04479
#            [3]: 0.62798
#            [4]: 0.02184
```

Other commands on `/dev/gnuai-neuron`:

| Command | Effect |
|---|---|
| `status` | JSON state (layers, neurons, loaded, input) |
| `load <path>` | loads a .nn v5 |
| `reset` | resets the weights |
| `10,20,5` | sets the topology (before load if no model) |
| `input v0,...,v9` | propagates an input vector, returns the outputs |

## 5. gnuaictl CLI

```sh
gnuaictl /dev/gnuai-neuron 'status'
gnuaictl /dev/gnuai-neuron 'load /home/claire/GNU-AI/model-hf-v2.nn'
gnuaictl /dev/gnuai-orch '{"command":"status"}'
```

## 6. Available models

| File | Data | MSE |
|---|---|---|
| `model-hf-v2.nn` | 64 552 HF pairs (EN/FR QA + code + 24k conversational) | ~0.025 |
| `model-hf-conv.nn` | 30k pairs (conversation focus) | 0.0257 |
| `model-hf-all.nn` | 39k pairs (first model) | 0.0297 |

Retrain:

```sh
python3 GNU-AI-SOFTWARE/scripts/make-training-cache.py hf-data/all.ndjson hf-data/training-cache.ndjson
python3 inference-translator/scripts/train-from-db.py \
  --cache hf-data/training-cache.ndjson --topology 10,20,5 \
  --epochs 40 --max-records 64000 --out model-hf-v2.nn
```

## 7. Unload

```sh
sudo rmmod gnuai_neuron gnuai_core
```

## Troubleshooting

- `Unknown symbol in module` → build `gnuai-core` first, then `KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers`
- `File exists` on insmod → module already loaded (`lsmod | grep gnuai`)
- Model not loaded → check the absolute path in `load <path>`
