# Charger un modèle .nn dans le module Linux gnuai-neuron

## 1. Builder et charger les modules

```sh
cd GNU-Linux/src/gnuai-core && make && sudo insmod gnuai_core.ko
cd ../gnuai-neuron && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers && sudo insmod gnuai_neuron.ko
# → crée /dev/gnuai-neuron
```

## 2. Charger le modèle

```sh
echo "load /path/to/model.nn" | sudo tee /dev/gnuai-neuron
# → {"ok": true, "loaded": true}
```

## 3. Vérifier

```sh
echo "status" | sudo tee /dev/gnuai-neuron > /dev/null && cat /dev/gnuai-neuron
# → {"layers": 3, "neurons": 5, "loaded": 1, "input": 10}
```

## 4. Inférence

```sh
echo "input 0.1,0.2,...,1.0" | sudo tee /dev/gnuai-neuron > /dev/null
cat /dev/gnuai-neuron
# → Output: [0]: 0.031 ... [4]: ...
```

## Avec gnuaictl

```sh
gnuaictl /dev/gnuai-neuron 'status'
gnuaictl /dev/gnuai-neuron 'load /path/to/model.nn'
```
