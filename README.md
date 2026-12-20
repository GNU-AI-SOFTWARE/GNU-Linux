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

## Build & test

```sh
make            # modules (KDIR=/lib/modules/$(uname -r)/build) + userspace
make check      # tests espace utilisateur (protocole) + build modules
sudo insmod src/gnuai-core/gnuai_core.ko
sudo insmod src/gnuai-neuron/gnuai_neuron.ko
sudo insmod src/gnuai-orch/gnuai_orch.ko
sudo insmod src/gnuai-db/gnuai_db.ko
sudo insmod src/gnuai-fs/gnuai_fs.ko
sudo mount -t gnuai none /gnuai
./src/user/gnuaictl /gnuai/orchestrate '{"command": "status"}'
```

Licence : GPL-3.0-or-later — © 2026 Claire Marie Coralie Énée

## Accès utilisateurs (hôte Debian testé)

Les devices `/dev/gnuai-*` sont `root:gnuai 0660` (règle udev
`udev/99-gnuai.rules`). Les utilisateurs `claire`, `marie`, `coralie`
(groupe `gnuai`) peuvent utiliser `gnuaictl` directement ; un utilisateur
hors du groupe obtient `Permission denied`. Le filesystem `gnuai` est
montable en user namespace (`FS_USERNS_MOUNT`) : `unshare -rm` puis
`mount -t gnuai none ~/mnt-gnuai`.
