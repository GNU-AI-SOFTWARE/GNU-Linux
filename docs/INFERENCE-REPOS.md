# Dépôts inférence — manifeste

Tous les dépôts du projet GNU-AI-SOFTWARE contenant de l'inférence sont
référencés ici en submodules (voir `.gitmodules`, `git submodule update
--init --recursive`) :

| Dépôt (submodule) | Rôle inférence | Module kernel Linux correspondant |
|---|---|---|
| `translators/inference-translator` | `hurd-vm/launch_inference.py`, `/submit`, `/reply`, scripts `train-from-db.py` / `evaluate-model.py` / `promote-model.py` | `/dev/gnuai-llmN` (fleet gérée par `gnuai-orch`) |
| `translators/neuron-translator` | forward sigmoïde, format `.nn`, `scripts/train_nn.py` | `gnuai-neuron` (`/dev/gnuai-neuron`, Q16.16) |
| `translators/orchestrator-translator` | `/orchestrate`, flotte de 32 `/llm`, `scripts/gnuai.sh` | `gnuai-orch` (`/dev/gnuai-orch` + sysfs `fleet/online`) |
| `translators/data-base-translator` | persistance `/db`, PostgreSQL, `test_engine`/`test_shard` | `gnuai-db` (`/dev/gnuai-db` + démon libpq) |
| `translators/httpfs-translator` | données d'entraînement Hugging Face via HTTP | `gnuai-fs` (montage `gnuai`) + daemon réseau |
| `translators/agent-translator` | agents `.md` (kernel-team, etc.) | orchestrés via `/dev/gnuai-orch` |
| `translators/agent-translator-cli` | CLI agent | `gnuaictl` (src/user) |

## Point d'entrée Linux

Sur l'hôte Debian, l'inférence se fait par le protocole ligne JSON :

    gnuaictl /dev/gnuai-orch '{"command": "submit", "instances": 32, ...}'
    gnuaictl /dev/gnuai-llm1 'status'
    gnuaictl /gnuai/llm1 'input 1.0,0.5'      # après mount -t gnuai

Le forward pass GPU passe par les ioctls dma-buf
(`GNUAI_NEURON_LOAD` / `GNUAI_NEURON_FORWARD`) — poids en mémoire GPU
via DRM PRIME, ou udmabuf pour les tests.
