# GNU AI sur Linux — Guide complet

SPDX-License-Identifier: GPL-3.0-or-later

Ce document décrit comment builder, charger et utiliser les modules kernel
GNU AI sur Linux (hôte `gnu-ai`, kernel 6.12), charger un modèle `.nn`
dans le neurone, et interroger le système.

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
│  gnuai_core.ko   — channels, bus commun                 │
│  gnuai_neuron.ko — /dev/gnuai-neuron (réseau .nn v5)    │
│  gnuai_db.ko     — /dev/gnuai-db (pont PostgreSQL)      │
│  gnuai_orch.ko   — /dev/gnuai-orch (flotte de neurones) │
│  gnuai_fs.ko     — filesystem gnuai (mount /gnuai)      │
└─────────────────────────────────────────────────────────┘
```

## 1. Builder les modules

```sh
cd ~/GNU-AI/GNU-Linux/src/gnuai-core && make
cd ../gnuai-neuron && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers
cd ../gnuai-db     && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers
# gnuai-orch et gnuai-fs : idem
```

Prérequis : `linux-headers-$(uname -r)` installé.

## 2. Charger les modules (root)

```sh
sudo insmod src/gnuai-core/gnuai_core.ko
sudo insmod src/gnuai-neuron/gnuai_neuron.ko
# → crée /dev/gnuai-neuron (crw-rw---- root:gnuai)
```

Vérifier :

```sh
lsmod | grep gnuai
ls -la /dev/gnuai-*
```

## 3. Charger un modèle .nn dans le neurone

```sh
# Le modèle (v5, topologie 10,20,5) :
echo "load /home/claire/GNU-AI/model-hf-v2.nn" | sudo tee /dev/gnuai-neuron
# → {"ok": true, "loaded": true}

# Vérifier :
echo "status" | sudo tee /dev/gnuai-neuron > /dev/null && cat /dev/gnuai-neuron
# → {"layers": 3, "neurons": 5, "loaded": 1, "input": 10}
```

## 4. Inférence (écrire un vecteur, lire la sortie)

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

Autres commandes sur `/dev/gnuai-neuron` :

| Commande | Effet |
|---|---|
| `status` | état JSON (layers, neurons, loaded, input) |
| `load <path>` | charge un .nn v5 |
| `reset` | réinitialise les poids |
| `10,20,5` | définit la topologie (avant load si pas de modèle) |
| `input v0,...,v9` | propage un vecteur d'entrée, retourne les sorties |

## 5. CLI gnuaictl

```sh
gnuaictl /dev/gnuai-neuron 'status'
gnuaictl /dev/gnuai-neuron 'load /home/claire/GNU-AI/model-hf-v2.nn'
gnuaictl /dev/gnuai-orch '{"command":"status"}'
```

## 6. Modèles disponibles

| Fichier | Données | MSE |
|---|---|---|
| `model-hf-v2.nn` | 64 552 paires HF (QA EN/FR + code + 24k conversationnelles) | ~0.025 |
| `model-hf-conv.nn` | 30k paires (focus conversation) | 0.0257 |
| `model-hf-all.nn` | 39k paires (premier modèle) | 0.0297 |

Réentraîner :

```sh
python3 GNU-AI-SOFTWARE/scripts/make-training-cache.py hf-data/all.ndjson hf-data/training-cache.ndjson
python3 inference-translator/scripts/train-from-db.py \
  --cache hf-data/training-cache.ndjson --topology 10,20,5 \
  --epochs 40 --max-records 64000 --out model-hf-v2.nn
```

## 7. Décharger

```sh
sudo rmmod gnuai_neuron gnuai_core
```

## Dépannage

- `Unknown symbol in module` → builder `gnuai-core` d'abord, puis `KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers`
- `File exists` sur insmod → module déjà chargé (`lsmod | grep gnuai`)
- Modèle non chargé → vérifier le chemin absolu dans `load <path>`
