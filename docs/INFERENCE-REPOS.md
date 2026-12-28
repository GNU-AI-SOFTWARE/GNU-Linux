# Inference repos — manifest

All the repos of the GNU-AI-SOFTWARE project that contain inference are
referenced here as submodules (see `.gitmodules`, `git submodule update
--init --recursive`):

| Repo (submodule) | Inference role | Corresponding Linux kernel module |
|---|---|---|
| `translators/inference-translator` | `hurd-vm/launch_inference.py`, `/submit`, `/reply`, scripts `train-from-db.py` / `evaluate-model.py` / `promote-model.py` | `/dev/gnuai-llmN` (fleet managed by `gnuai-orch`) |
| `translators/neuron-translator` | sigmoid forward, `.nn` format, `scripts/train_nn.py` | `gnuai-neuron` (`/dev/gnuai-neuron`, Q16.16) |
| `translators/orchestrator-translator` | `/orchestrate`, fleet of 32 `/llm`, `scripts/gnuai.sh` | `gnuai-orch` (`/dev/gnuai-orch` + sysfs `fleet/online`) |
| `translators/data-base-translator` | `/db` persistence, PostgreSQL, `test_engine`/`test_shard` | `gnuai-db` (`/dev/gnuai-db` + libpq daemon) |
| `translators/httpfs-translator` | Hugging Face training data over HTTP | `gnuai-fs` (`gnuai` mount) + network daemon |
| `translators/agent-translator` | `.md` agents (kernel-team, etc.) | orchestrated via `/dev/gnuai-orch` |
| `translators/agent-translator-cli` | agent CLI | `gnuaictl` (src/user) |

## Linux entry point

On the Debian host, inference goes through the JSON line protocol:

    gnuaictl /dev/gnuai-orch '{"command": "submit", "instances": 32, ...}'
    gnuaictl /dev/gnuai-llm1 'status'
    gnuaictl /gnuai/llm1 'input 1.0,0.5'      # after mount -t gnuai

The GPU forward pass goes through the dma-buf ioctls
(`GNUAI_NEURON_LOAD` / `GNUAI_NEURON_FORWARD`) — weights in GPU memory
via DRM PRIME, or udmabuf for tests.
