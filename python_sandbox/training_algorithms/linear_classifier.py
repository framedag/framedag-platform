# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Example custom training algorithm: numpy image linear classifier.

This file is a valid training algorithm source that can be pasted into
Studio -> Model Training -> New Training Algorithm.

Contract:
    train(dataset, config, ctx) -> {"metrics": {...}, "model": {...}}

The dataset samples point at image files written by the control plane.
"""
from __future__ import annotations

import numpy as np
from PIL import Image


def _load_vector(path: str, size: int) -> np.ndarray:
    img = Image.open(path).convert("RGB").resize((size, size))
    arr = np.asarray(img, dtype=np.float32) / 255.0
    return arr.reshape(-1)


def train(dataset, config, ctx):
    labels = list(dataset.get("labels", []))
    if len(labels) < 2:
        raise ValueError("classification requires at least two labels")
    samples = list(dataset.get("samples", []))
    if not samples:
        raise ValueError("dataset has no samples")

    input_size = int(config.get("input_size", 16))
    epochs = int(config.get("epochs", 8))
    lr = float(config.get("learning_rate", 0.05))
    l2 = float(config.get("l2", 0.0001))
    seed = int(config.get("seed", 42))
    val_ratio = float(config.get("val_ratio", 0.25))

    rng = np.random.default_rng(seed)
    order = rng.permutation(len(samples))
    xs, ys = [], []
    label_to_idx = {name: i for i, name in enumerate(labels)}
    for i in order:
        sample = samples[i]
        label = sample.get("label", "")
        if label not in label_to_idx:
            continue
        image_path = sample.get("imagePath") or sample.get("image_path", "")
        try:
            vec = _load_vector(image_path, input_size)
        except Exception as exc:  # noqa: BLE001
            ctx.log(f"skip unreadable sample {sample.get('id', i)}: {exc}")
            continue
        xs.append(vec)
        ys.append(label_to_idx[label])

    if len(xs) < 2:
        raise ValueError("not enough readable samples")

    x = np.stack(xs).astype(np.float32)
    y = np.asarray(ys, dtype=np.int64)
    n = x.shape[0]
    classes = len(labels)
    val_count = max(1, int(round(n * val_ratio))) if n > 1 else 0
    if val_count >= n:
        val_count = 0
    val_idx = np.arange(n - val_count, n)
    train_idx = np.arange(0, n - val_count)
    if len(train_idx) == 0:
        train_idx = np.arange(n)

    # Standardize using training split statistics.
    mean = x[train_idx].mean(axis=0, keepdims=True)
    std = x[train_idx].std(axis=0, keepdims=True) + 1e-6
    x = (x - mean) / std
    x_train, y_train = x[train_idx], y[train_idx]
    x_val, y_val = x[val_idx], y[val_idx]

    w = np.zeros((x.shape[1], classes), dtype=np.float32)
    b = np.zeros((classes,), dtype=np.float32)
    onehot = np.eye(classes, dtype=np.float32)[y_train]

    def softmax(logits):
        logits = logits - logits.max(axis=1, keepdims=True)
        exp = np.exp(logits)
        return exp / exp.sum(axis=1, keepdims=True)

    history = []
    for epoch in range(1, epochs + 1):
        logits = x_train @ w + b
        probs = softmax(logits)
        loss = float(-np.mean(np.log(probs[np.arange(len(y_train)), y_train] + 1e-9)))
        grad_logits = (probs - onehot) / len(y_train)
        w -= lr * (x_train.T @ grad_logits + l2 * w)
        b -= lr * grad_logits.sum(axis=0)

        val_acc = 0.0
        val_loss = 0.0
        if len(x_val):
            vlogits = x_val @ w + b
            vprobs = softmax(vlogits)
            val_acc = float(np.mean(np.argmax(vprobs, axis=1) == y_val))
            val_loss = float(-np.mean(np.log(vprobs[np.arange(len(y_val)), y_val] + 1e-9)))
        history.append(
            {
                "epoch": epoch,
                "trainLoss": loss,
                "valLoss": val_loss,
                "valAccuracy": val_acc,
            }
        )
        ctx.report_progress(
            epoch=epoch,
            total_epochs=epochs,
            train_loss=loss,
            val_loss=val_loss,
            val_accuracy=val_acc,
        )
        ctx.log(f"epoch {epoch}/{epochs} loss={loss:.4f} val_acc={val_acc:.3f}")

    model_path = ctx.path("linear_classifier.npz")
    np.savez(model_path, w=w, b=b, mean=mean, std=std, input_size=input_size)
    return {
        "metrics": {
            "epochs": epochs,
            "trainLoss": history[-1]["trainLoss"],
            "valLoss": history[-1]["valLoss"],
            "valAccuracy": history[-1]["valAccuracy"],
            "history": history,
            "accuracy": history[-1]["valAccuracy"],
        },
        "model": {
            "modelPath": model_path,
            "labels": labels,
            "inputSize": input_size,
            "device": str(config.get("device", "cpu")),
        },
    }
