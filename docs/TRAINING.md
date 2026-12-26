# Training ANCLE-LM

ANCLE-LM is the token model behind ANCLE's neural entropy coding. It predicts the probability of
each quantised MDCT coefficient token from 12 causal context features. The training data is made
by libancle itself: `ancle.Extractor` runs the real encoder analysis and quantisation and returns
every coded token with its features, so the model sees exactly what the codec computes.

## Quick start

```bash
cmake -S ancle -B ancle/build -G Ninja && ninja -C ancle/build    # the trainer uses libancle.so
cd python
python3 -m ancle_lm.train --config configs/ancle-lm-v1.json             # new run
python3 -m ancle_lm.train --config configs/ancle-lm-v1.json --resume    # continue
python3 -m ancle_lm.train --config configs/ancle-lm-v1.json --device cpu   # force CPU
```

The run directory (`out_dir`) gets:

* `ckpt.pt` — resumable checkpoint (model, optimiser, step, RNG states)
* `best.pt` — best validation checkpoint
* `log.jsonl` — training and validation metrics; `tensorboard/` if tensorboard is installed
* `config.json` — the exact configuration used
* `<name>.anlm` — the exported integer model, checked bit-exact against libancle

## Configuration

```json
{
  "name": "ancle-lm-v1",
  "out_dir": "runs/ancle-lm-v1",
  "seed": 1234,
  "model": {"hidden1": 32, "hidden2": 32},
  "train_sources": [
    {"type": "local", "paths": ["/data/music/**/*.flac", "/data/speech/*.wav"]},
    {"type": "hf", "name": "ray0rf1re/UltraMusic", "split": "train", "audio_column": "audio",
     "max_examples": 20000}
  ],
  "val_sources": [{"type": "local", "paths": ["/data/val/*.wav"], "shuffle": false}],
  "qualities": [-2, 0, 2, 4, 6, 8, 10],
  "val_qualities": [0, 4, 8],
  "batch_size": 16384,
  "buffer_tokens": 4000000,
  "lr": 0.003, "min_lr": 0.0001, "warmup_steps": 200, "steps": 20000,
  "eval_every": 1000, "save_every": 1000, "log_every": 100
}
```

* `train_sources`: any mix of local files (anything libsndfile reads, anything else through
  ffmpeg) and Hugging Face datasets streamed with `datasets` (`streaming=True`, nothing is
  downloaded in full). Sources are read in a loop.
* `qualities`: each audio file is tokenised at a random encoder quality from this list, so the model
  learns the token statistics of every bitrate.
* `buffer_tokens`: size of the shuffle buffer in tokens (12 bytes each, plus labels).
* `model`: hidden layer sizes. The integer format allows up to 1024 units per layer; the decoder
  cost is about `12·h1 + h1·h2 + 16·h2` multiply-adds per coded coefficient.
* `chunk_seconds`, `max_channels` (2), `val_max_tokens`, `grad_clip`, `weight_decay`, `device`.

## How the model stays bit-exact

Training uses quantisation-aware training: weights are rounded to int16 (scale 1024), biases to
int32 (scale 2^14), and every hidden activation goes through the same `(acc + 512) >> 10` and
clamp to 0..255 that `ancle/src/tokenmodel.cpp` uses, with straight-through gradients. After
training, `int_predict` (NumPy, int64) and libancle's `TokenModel::predict` are compared on 200,000
validation tokens; the export fails if a single frequency differs.

## Using a trained model

```bash
cp runs/ancle-lm-v1/ancle-lm-v1.anlm ancle/models/
python3 ancle/tools/embed_model.py ancle/models/ancle-lm-v1.anlm   # make it the built-in default
ninja -C ancle/build
./ancle/build/ancle encode in.wav out.ancl --entropy mix --model ancle/models/ancle-lm-v1.anlm
```

Streams record the model's hash. A decoder needs the same model (built in, in
`~/.local/share/ancle/models`, or given with `--model`); it never downloads one.

## Evaluating

`python3 -m ancle_lm.evaluate --model M.anlm FILES...` encodes each file with ACM, LM and MIX
at the same quantisation and reports the size of each: the quantised audio is identical, so the
size difference is exactly what the model saves.

## How the built-in model was made

`ancle/models/ancle-lm-v1-big.anlm` (SHA-256 `1a253389e0597d75...`) comes from
`python/configs/ancle-lm-v1-big.json`: 64 and 48 hidden units, 6,000 steps of 16,384 tokens, on
CPU (4 cores shared with a second run, about 50,000 tokens/s, so roughly 40 minutes). Training data: ESC-50 folds 1–4 and ten
librosa example recordings; validation: ESC-50 fold 5 files starting `5-1` and the six PEAQ tuning
excerpts. Final validation: 1.4569 bit/token against 1.4717 for the adaptive context model.
`configs/ancle-lm-v1.json` is the same run with 32 and 32 units (1.4621 bit/token, slightly less
gain on real files, see `BENCHMARKS.md`).

The paths in both configs are the build machine's (`/root/data/...`); point them at your own data.
With more and more varied music (for example `ray0rf1re/UltraMusic` through the `hf` source) the
model should gain more. A new model gets a new hash, and streams record the hash, so old files
keep decoding only while their model is still available (built in, or as a `.anlm` file in a model
directory).
