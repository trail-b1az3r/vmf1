#!/usr/bin/env python3
"""Train ANCLE-LM, the token model behind ANCLE's neural entropy coding.

    python -m ancle_lm.train --config configs/ancle-lm-v1.json            # new run
    python -m ancle_lm.train --config configs/ancle-lm-v1.json --resume   # continue a run

The run directory gets: ckpt.pt (resumable checkpoint), best.pt, log.jsonl, tensorboard/ (if
tensorboard is installed), config.json (frozen copy) and <name>.anlm (exported integer model,
verified bit-exact against libancle).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import random
import sys
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn.functional as F

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import ancle  # noqa: E402
from ancle_lm.data import TokenStream, acm_bits, load_validation  # noqa: E402
from ancle_lm.model import TokenModel, bits_from_freqs, int_predict  # noqa: E402

DEFAULTS = {
    "name": "ancle-lm-v1",
    "out_dir": "runs/ancle-lm-v1",
    "seed": 1234,
    "model": {"hidden1": 32, "hidden2": 32},
    "train_sources": [],
    "val_sources": [],
    "qualities": [1, 3, 5, 7, 9],
    "val_qualities": [3, 6, 9],
    "max_channels": 2,
    "chunk_seconds": 30.0,
    "buffer_tokens": 2000000,
    "batch_size": 8192,
    "lr": 3e-3,
    "min_lr": 1e-4,
    "warmup_steps": 200,
    "steps": 20000,
    "weight_decay": 0.0,
    "grad_clip": 1.0,
    "eval_every": 1000,
    "save_every": 1000,
    "log_every": 100,
    "val_max_tokens": 3000000,
    "device": "auto",
}


def load_config(path):
    cfg = json.loads(Path(path).read_text())
    out = dict(DEFAULTS)
    out.update(cfg)
    out["model"] = {**DEFAULTS["model"], **cfg.get("model", {})}
    return out


def lr_at(step, cfg):
    if step < cfg["warmup_steps"]:
        return cfg["lr"] * (step + 1) / cfg["warmup_steps"]
    t = (step - cfg["warmup_steps"]) / max(1, cfg["steps"] - cfg["warmup_steps"])
    return cfg["min_lr"] + 0.5 * (cfg["lr"] - cfg["min_lr"]) * (1 + math.cos(math.pi * min(1.0, t)))


def evaluate(model, val, device):
    feats, acm, syms = val
    model.eval()
    with torch.no_grad():
        nll = 0.0
        for i in range(0, len(syms), 262144):
            f = torch.from_numpy(feats[i:i + 262144]).to(device)
            s = torch.from_numpy(syms[i:i + 262144].astype(np.int64)).to(device)
            nll += F.cross_entropy(model(f), s, reduction="sum").item()
    model.train()
    float_bits = nll / math.log(2) / len(syms)
    exact = int_predict(model.int_params(), feats)
    int_bits = bits_from_freqs(exact, syms).mean()
    return float_bits, float(int_bits)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", required=True)
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--device", default=None, help="cpu, cuda, cuda:1 ... (default: config or auto)")
    ap.add_argument("--steps", type=int, default=None, help="override total steps")
    args = ap.parse_args()
    cfg = load_config(args.config)
    if args.steps:
        cfg["steps"] = args.steps
    dev = args.device or cfg["device"]
    if dev == "auto":
        dev = "cuda" if torch.cuda.is_available() else "cpu"
    device = torch.device(dev)
    out = Path(cfg["out_dir"])
    out.mkdir(parents=True, exist_ok=True)
    (out / "config.json").write_text(json.dumps(cfg, indent=2))

    random.seed(cfg["seed"]); np.random.seed(cfg["seed"]); torch.manual_seed(cfg["seed"])
    model = TokenModel(cfg["model"]["hidden1"], cfg["model"]["hidden2"]).to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=cfg["lr"], weight_decay=cfg["weight_decay"])
    step, best = 0, float("inf")
    ckpt_path = out / "ckpt.pt"
    if args.resume and ckpt_path.exists():
        ck = torch.load(ckpt_path, map_location=device, weights_only=False)
        model.load_state_dict(ck["model"]); opt.load_state_dict(ck["opt"])
        step, best = ck["step"], ck["best"]
        torch.set_rng_state(ck["torch_rng"]); np.random.set_state(ck["np_rng"]); random.setstate(ck["py_rng"])
        print(f"[train] resumed from step {step} (best val {best:.4f} bit/token)")
    # Different data order after a resume (streams cannot be rewound exactly).
    stream = TokenStream(cfg["train_sources"], cfg["qualities"], seed=cfg["seed"] + step,
                         buffer_tokens=cfg["buffer_tokens"], max_channels=cfg["max_channels"],
                         chunk_seconds=cfg["chunk_seconds"])
    print("[train] loading validation set ...", flush=True)
    val = load_validation(cfg["val_sources"], cfg["val_qualities"], cfg["max_channels"], cfg["val_max_tokens"])
    base = acm_bits(val[1], val[2]).mean()
    print(f"[train] validation: {len(val[2]):,} tokens; adaptive context model baseline {base:.4f} bit/token",
          flush=True)
    tb = None
    try:
        from torch.utils.tensorboard import SummaryWriter
        tb = SummaryWriter(str(out / "tensorboard"))
    except Exception:  # noqa: BLE001
        pass
    log = open(out / "log.jsonl", "a")
    t0, seen, run_loss = time.time(), 0, 0.0
    while step < cfg["steps"]:
        for g in opt.param_groups:
            g["lr"] = lr_at(step, cfg)
        f, s = stream.batch(cfg["batch_size"])
        f = torch.from_numpy(f).to(device)
        s = torch.from_numpy(s).to(device)
        loss = F.cross_entropy(model(f), s)
        opt.zero_grad(set_to_none=True)
        loss.backward()
        if cfg["grad_clip"]:
            torch.nn.utils.clip_grad_norm_(model.parameters(), cfg["grad_clip"])
        opt.step()
        step += 1
        seen += len(s)
        run_loss += loss.item()
        if step % cfg["log_every"] == 0:
            el = time.time() - t0
            bpt = run_loss / cfg["log_every"] / math.log(2)
            print(f"[train] step {step}/{cfg['steps']}  {bpt:.4f} bit/token  lr {lr_at(step, cfg):.2e}  "
                  f"{seen / el:,.0f} tok/s  audio seen {stream.seconds / 3600:.2f} h", flush=True)
            log.write(json.dumps({"step": step, "train_bits": bpt, "lr": lr_at(step, cfg)}) + "\n"); log.flush()
            if tb:
                tb.add_scalar("train/bits_per_token", bpt, step)
            run_loss = 0.0
        if step % cfg["eval_every"] == 0 or step == cfg["steps"]:
            fb, ib = evaluate(model, val, device)
            print(f"[eval] step {step}: val {fb:.4f} bit/token (float), {ib:.4f} (exact integer), "
                  f"ACM baseline {base:.4f}  ->  {100 * (1 - ib / base):+.2f}%", flush=True)
            log.write(json.dumps({"step": step, "val_float": fb, "val_int": ib, "acm": float(base)}) + "\n"); log.flush()
            if tb:
                tb.add_scalar("val/bits_per_token_int", ib, step)
            if ib < best:
                best = ib
                torch.save({"model": model.state_dict(), "cfg": cfg, "step": step, "val": ib}, out / "best.pt")
        if step % cfg["save_every"] == 0 or step == cfg["steps"]:
            torch.save({"model": model.state_dict(), "opt": opt.state_dict(), "step": step, "best": best,
                        "torch_rng": torch.get_rng_state(), "np_rng": np.random.get_state(),
                        "py_rng": random.getstate(), "cfg": cfg}, ckpt_path)
    # Export the best checkpoint and verify that libancle computes the same distributions.
    ck = torch.load(out / "best.pt", map_location="cpu", weights_only=False)
    final = TokenModel(cfg["model"]["hidden1"], cfg["model"]["hidden2"])
    final.load_state_dict(ck["model"])
    path = out / f"{cfg['name']}.anlm"
    h = final.export(path, cfg["name"])
    feats = val[0][:200000]
    a = ancle.model_predict(path, feats)
    b = int_predict(final.int_params(), feats)
    if not np.array_equal(a, b):
        print("[export] ERROR: libancle and Python integer inference disagree", file=sys.stderr)
        sys.exit(1)
    print(f"[export] {path} (hash {h}), val {ck['val']:.4f} bit/token, verified bit-exact against libancle")


if __name__ == "__main__":
    main()
