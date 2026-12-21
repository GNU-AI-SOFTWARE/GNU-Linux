# GNU-Linux

GNU AI sous Linux : **modules noyau** pour utiliser GNU AI en espace
utilisateur et **compatible GPU**, dérivés des translators GNU/Hurd du
projet [GNU-AI-SOFTWARE](https://github.com/GNU-AI-SOFTWARE).

- Branche : `feat/linux-kernel-translators`
- Modules : `gnuai-core` (canaux de lignes), `gnuai-neuron` (forward
  sigmoïde + dma-buf/GPU), `gnuai-orch` (file de runs + flotte),
  `gnuai-db` (pont PostgreSQL), `gnuai-fs` (système de fichiers
  « translator » façon FUSE : `mount -t gnuai none /gnuai`)
- Espace utilisateur (C23) : `gnuaictl`, `gnuai-*-daemon`
- Docs : [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
  [docs/PORTING-HURD-TRANSLATORS.md](docs/PORTING-HURD-TRANSLATORS.md)
- Référence noyau téléchargée : clone shallow de torvalds/linux +
  `fs/fuse/*`, `include/linux/fuse.h`, `dma-buf.h` (voir
  `../linux-src/ref`)

## Build & test (hôte Debian 13, noyau 6.12 testé)

Prérequis une fois : `sudo apt-get install -y --no-install-recommends
linux-headers-$(uname -r) flex bison libelf-dev dwarves postgresql-17
libpq-dev`.

```sh
git submodule update --init --recursive   # les 7 dépôts traducteurs Hurd
make            # 5 modules .ko (KDIR=/lib/modules/$(uname -r)/build) + userspace C23
sudo sh tests/run-tests.sh                # ALL TESTS OK : build + protocole + smoke live
```

Le smoke live charge les modules, interroge `/dev/gnuai-*`, monte
`gnuai`, puis décharge. En manuel :

```sh
for m in gnuai-core/gnuai_core gnuai-neuron/gnuai_neuron gnuai-orch/gnuai_orch \
         gnuai-db/gnuai_db gnuai-fs/gnuai_fs; do sudo insmod src/$m.ko; done
sudo mount -t gnuai none /gnuai
./src/user/gnuaictl /gnuai/orchestrate '{"command": "status"}'
./src/user/gnuaictl /gnuai/llm1 '2,2'            # topologie (Q16.16, pas de FPU en kernel)
./src/user/gnuaictl /gnuai/llm1 'input 1.0,0.5'  # forward pass
# déchargement propre :
sudo umount /gnuai
for m in gnuai_fs gnuai_db gnuai_orch gnuai_neuron gnuai_core; do sudo rmmod $m; done
```

Chemin GPU : ioctls `GNUAI_NEURON_LOAD` / `GNUAI_NEURON_FORWARD` sur
`/dev/gnuai-neuron` — poids en dma-buf (DRM PRIME) ou udmabuf pour les
tests. Le réseau tourne en virgule fixe Q16.16 (le noyau interdit la
virgule flottante).

## Tests des 7 traducteurs Hurd sur l'hôte

```sh
export GNUAI_ROOT=/home/claire/GNU-AI   # requis par les e2e cross-dépôts
cd $GNUAI_ROOT/<repo> && ./autogen.sh && ./configure && make -j4 && make check
# Résultats : neuron 6/6, inference 19/19, data-base 7 PASS/0 FAIL,
#             orchestrator tous PASS, httpfs 12/12
```

Pièges : nettoyer les processus/clusters fantômes (ports 18097, 5499,
`/tmp/tmp.*/cluster`) entre deux runs ; ne pas lancer `make check` de
deux dépôts en même temps.

Licence : GPL-3.0-or-later — © 2026 Claire Marie Coralie Énée

## Accès utilisateurs (hôte Debian testé)

Les devices `/dev/gnuai-*` sont `root:gnuai 0660` (règle udev
`udev/99-gnuai.rules`). Les utilisateurs `claire`, `marie`, `coralie`
(groupe `gnuai`) peuvent utiliser `gnuaictl` directement ; un utilisateur
hors du groupe obtient `Permission denied`. Le filesystem `gnuai` est
montable en user namespace (`FS_USERNS_MOUNT`) : `unshare -rm` puis
`mount -t gnuai none ~/mnt-gnuai`.

## Lancer l'inférence sur l'hôte (équivalent de launch_inference.py)

```sh
# la pile "noeuds" en file pairs + cluster PG jetable, puis le client :
sh /home/claire/GNU-AI/inference-translator/hurd-vm/launch_inference_host.sh --batch - <<'CMDS'
/status
/reply Donne trois conseils pour rester en bonne santé
/quit
CMDS
# interactif : sans --batch ; avec INFERENCE_TRAINING=<cache.ndjson> pour /reply
```

## Entraîner GNU AI sur l'hôte avec les données HuggingFace

```sh
# 1. ingérer hf-data/ (849 Mo : ndjson/jsonl/json/parquet) dans /db :
#    cluster PG jetable + db-translator, une ligne training_data par record
#    (checksum sha256, dédoublonnage automatique)
# 2. entraîner (le cache vectorisé vient des mêmes données HF) :
cd /home/claire/GNU-AI/inference-translator
python3 scripts/train-from-db.py --cache /home/claire/GNU-AI/hf-data/training-cache.ndjson \
    --topology 10,20,5 --epochs 3 --max-records 3000 --out /tmp/gnuai-hf-model.nn --check
# 3. charger le modèle dans le neurone (module noyau, commande texte) :
sudo src/user/gnuaictl /dev/gnuai-neuron 'load /tmp/gnuai-hf-model.nn'
sudo src/user/gnuaictl /dev/gnuai-neuron 'input 1.0,0.5,0.2,0.0,0.0,0.0,0.0,0.0,0.0,0.0'
#    -> {"ok": true, "outputs": 5}
```

Résultat constaté sur l'hôte (noyau 6.12.122) : **662 384 lignes**
`training_data` ingérées en bulk (COPY, 910 Mo, 8 sources HF, dédoublonnage
sha256), **283 464 paires** vectorisées, deux modèles `.nn` v5 (10,20,5,
300 poids) entraînés — 100k paires × 2 époques (mse 0.0224 → 0.0214,
`/tmp/gnuai-hf-full.nn`) et les 283 464 paires complètes × 1 époque
(mse 0.065, `/tmp/gnuai-hf-all.nn`) — chargés dans `gnuai-neuron`
(`load` → `loaded: 1`, forward → `outputs: 5`), `/reply` ancré sur le cache HF.
