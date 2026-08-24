#!/usr/bin/env python3
"""Fine-tune an isolated YOLO11 checkpoint with reviewed 4K hard examples."""

from __future__ import annotations

import argparse
from pathlib import Path


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--weights",
        type=Path,
        default=Path(
            "/tmp/alertgateway_yolo11_4k/runs/"
            "yolo11n_4k_photos_20e_cuda/weights/best.pt"
        ),
    )
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument(
        "--project",
        type=Path,
        default=Path("/tmp/alertgateway_yolo11_4k/runs"),
    )
    parser.add_argument("--name", default="yolo11n_hard_mix_20e_20260806")
    parser.add_argument("--epochs", type=int, default=20)
    parser.add_argument("--batch", type=int, default=4)
    parser.add_argument("--imgsz", type=int, default=640)
    parser.add_argument("--device", default="0")
    parser.add_argument("--workers", type=int, default=2)
    parser.add_argument("--lr0", type=float, default=0.0005)
    parser.add_argument("--freeze", type=int, default=None)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if not args.weights.is_file():
        raise FileNotFoundError(args.weights)
    if not args.data.is_file():
        raise FileNotFoundError(args.data)
    output_dir = args.project / args.name
    if output_dir.exists():
        raise FileExistsError(f"refusing to reuse training output: {output_dir}")

    from ultralytics import YOLO

    print(f"weights={args.weights}")
    print(f"data={args.data}")
    print(f"output={output_dir}")
    print(
        "policy=AdamW lr0="
        f"{args.lr0} epochs={args.epochs} imgsz={args.imgsz} "
        f"batch={args.batch} device={args.device} amp=False freeze={args.freeze}"
    )

    model = YOLO(str(args.weights))
    train_kwargs = {
        "data": str(args.data),
        "epochs": args.epochs,
        "patience": 8,
        "batch": args.batch,
        "imgsz": args.imgsz,
        "device": args.device,
        "workers": args.workers,
        "project": str(args.project),
        "name": args.name,
        "exist_ok": False,
        "optimizer": "AdamW",
        "lr0": args.lr0,
        "lrf": 0.05,
        "cos_lr": True,
        "warmup_epochs": 1.0,
        "weight_decay": 0.0005,
        "mosaic": 0.5,
        "close_mosaic": 5,
        "scale": 0.35,
        "translate": 0.1,
        "fliplr": 0.5,
        "erasing": 0.2,
        "amp": False,
        "seed": 0,
        "deterministic": True,
        "plots": True,
    }
    if args.freeze is not None:
        train_kwargs["freeze"] = args.freeze

    model.train(**train_kwargs)
    best = output_dir / "weights" / "best.pt"
    if not best.is_file():
        raise FileNotFoundError(f"training finished without checkpoint: {best}")
    print(f"best={best}")
    print("No ONNX/RKNN export was performed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
