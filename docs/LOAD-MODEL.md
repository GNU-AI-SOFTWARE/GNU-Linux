# Loading a .nn model into the Linux gnuai-neuron module

## 1. Build and load the modules

```sh
cd GNU-Linux/src/gnuai-core && make && sudo insmod gnuai_core.ko
cd ../gnuai-neuron && make KBUILD_EXTRA_SYMBOLS=../gnuai-core/Module.symvers && sudo insmod gnuai_neuron.ko
# → creates /dev/gnuai-neuron
```

## 2. Load the model

```sh
echo "load /path/to/model.nn" | sudo tee /dev/gnuai-neuron
# → {"ok": true, "loaded": true}
```

## 3. Check

```sh
echo "status" | sudo tee /dev/gnuai-neuron > /dev/null && cat /dev/gnuai-neuron
# → {"layers": 3, "neurons": 5, "loaded": 1, "input": 10}
```

## 4. Inference

```sh
echo "input 0.1,0.2,...,1.0" | sudo tee /dev/gnuai-neuron > /dev/null
cat /dev/gnuai-neuron
# → Output: [0]: 0.031 ... [4]: ...
```

## With gnuaictl

```sh
gnuaictl /dev/gnuai-neuron 'status'
gnuaictl /dev/gnuai-neuron 'load /path/to/model.nn'
```
