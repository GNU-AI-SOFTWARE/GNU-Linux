#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# security-tests.sh — tests unitaires de sécurité/robustesse des modules
# noyau GNU/Linux (/dev/gnuai-*).
#
# Chaque scénario est adossé à un agent du dépôt GNU-AI-SOFTWARE
# (.opencode/agents/{kernel-team,offensive-team,verification-team}) :
# l'agent .md est chargé et son nom affiché avec le résultat du test.
#
# Usage: sudo sh tests/security-tests.sh
# Prérequis: modules gnuai_* chargés (lsmod | grep gnuai), /dev/gnuai-* en 0666.

set -u
AGENTS_DIR=${AGENTS_DIR:-/home/claire/GNU-AI/GNU-AI-SOFTWARE/.opencode/agents}
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS [$1] $2"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL [$1] $2"; }
agent() { # $1 = sous-dossier, $2 = nom de fichier agent
    f="$AGENTS_DIR/$1/$2"
    [ -f "$f" ] && echo "$(basename "$f")" || echo "$2"
}

DEV=/dev/gnuai-neuron
# drain: vide la fifo de sortie (réponses en retard) avant une sonde
drain() { timeout 1 cat "$DEV" >/dev/null 2>&1; sleep 0.2; }
# ask: drain + écrit la commande + lit la réponse
ask() { drain; printf '%s\n' "$1" > "$DEV" 2>/dev/null; sleep 0.3; timeout 2 head -8 "$DEV" 2>/dev/null; }
[ -c "$DEV" ] || { echo "SKIP: $DEV absent (modules non chargés)"; exit 77; }
chmod 666 /dev/gnuai-* 2>/dev/null

echo "== agents chargés depuis $AGENTS_DIR =="
for a in kernel-team/memory-allocator-engineer.md kernel-team/verification-engineer.md \
         offensive-team/fuzzing-binary-exploiter.md offensive-team/fault-injection-attacker.md \
         verification-team/chaos-engineer.md kernel-team/kernel-core-engineer.md; do
    [ -f "$AGENTS_DIR/$a" ] && echo "  agent: $a"
done

A_MEM=$(agent kernel-team memory-allocator-engineer.md)
A_VER=$(agent kernel-team verification-engineer.md)
A_FUZ=$(agent offensive-team fuzzing-binary-exploiter.md)
A_FLT=$(agent offensive-team fault-injection-attacker.md)
A_CHA=$(agent verification-team chaos-engineer.md)
A_CORE=$(agent kernel-team kernel-core-engineer.md)

echo "== 1. écriture surdimensionnée (> 1 MiB) -> EMSGSIZE attendu [$A_FUZ] =="
head -c 1200000 /dev/zero | tr '\0' 'A' > /tmp/gnuai-big-write 2>/dev/null
if cat /tmp/gnuai-big-write > "$DEV" 2>/dev/null; then
    bad "$A_FUZ" "write 1.2MB accepté"
else
    ok "$A_FUZ" "write 1.2MB refusé (EMSGSIZE)"
fi
rm -f /tmp/gnuai-big-write

echo "== 2. flood d'écritures -> rate limit (-EBUSY) [$A_CORE] =="
N=0; ACC=0
i=0; while [ $i -lt 3000 ]; do echo status > "$DEV" 2>/dev/null && ACC=$((ACC+1)); i=$((i+1)); done
if [ "$ACC" -lt 3000 ]; then ok "$A_CORE" "rate limit actif ($ACC/3000 acceptés)"; else bad "$A_CORE" "aucune limite de débit"; fi

sleep 1.2
echo "== 3. topologie invalide (couche > 4096) -> refusée [$A_VER] =="
R=$(ask '99999,5')
case "$R" in *error*|*invalid*) ok "$A_VER" "topo 99999 refusée: $R";; *) bad "$A_VER" "topo 99999 acceptée: $R";; esac

echo "== 4. parsing Q16.16 avec 40 chiffres -> refusé sans overflow [$A_MEM] =="
R=$(ask 'input 99999999999999999999999999999999999999.5,0,0,0,0,0,0,0,0,0')
case "$R" in *error*) ok "$A_MEM" "input trop long refusé: $R";; *) bad "$A_MEM" "input 40 chiffres: $R";; esac

echo "== 5. fichier .nn > 8 MiB -> -EFBIG, pas d'allocation 64 MiB [$A_MEM] =="
head -c 9000000 /dev/zero > /tmp/gnuai-big.nn 2>/dev/null
R=$(ask 'load /tmp/gnuai-big.nn')
case "$R" in *error*) ok "$A_MEM" "gros .nn refusé: $R";; *) bad "$A_MEM" "gros .nn accepté: $R";; esac
rm -f /tmp/gnuai-big.nn

echo "== 6. .nn invalide (mauvais magic) -> refusé [$A_FLT] =="
printf 'XXXX' > /tmp/gnuai-bad.nn
R=$(ask 'load /tmp/gnuai-bad.nn')
case "$R" in *error*) ok "$A_FLT" "mauvais magic refusé: $R";; *) bad "$A_FLT" "magic accepté: $R";; esac
rm -f /tmp/gnuai-bad.nn

echo "== 7. modèle valide + forward borné [$A_CHA] =="
R=$(ask 'load /home/claire/GNU-AI/hf-data/gnuai-hf-full.nn')
case "$R" in *'"loaded": true'*) ok "$A_CHA" "load ok: $R";; *) bad "$A_CHA" "load: $R";; esac
R=$(ask 'input 0.1,0.2,0.3,0.4,0.5,0.6,0.7,0.8,0.9,0.0' | tr '\n' ' ')
case "$R" in *Output:*"[0]:"*) ok "$A_CHA" "forward 5 valeurs: ${R%%Output*}Output...";; *) bad "$A_CHA" "forward: $R";; esac

echo "== 8. read renvoie EOF après la réponse (pas de freeze) [$A_CORE] =="
drain; printf 'status\n' > "$DEV" 2>/dev/null
timeout 3 cat "$DEV" >/dev/null 2>&1
if [ $? -eq 0 ]; then ok "$A_CORE" "read termine (EOF)"; else bad "$A_CORE" "read bloqué (freeze)"; fi

echo "== 9. aucune trace d'erreur noyau après les tests [$A_VER] =="
if dmesg 2>/dev/null | tail -50 | grep -qiE "gnuai.*(bug|oops|warning|hung)"; then
    bad "$A_VER" "dmesg contient des erreurs gnuai"
else
    ok "$A_VER" "dmesg propre"
fi

echo
echo "résultat: $PASS PASS, $FAIL FAIL"
[ "$FAIL" -eq 0 ]
