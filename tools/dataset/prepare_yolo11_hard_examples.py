#!/usr/bin/env python3
"""Prepare an isolated YOLO11 fine-tuning set with hard 4K video examples.

The existing photo train/validation split remains intact.  A manually reviewed
video session is added to train and a different manually reviewed session is
added to validation.  The frozen final-test directory is checked by image
hash and is never copied into the prepared set.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import os
import shutil
from collections import Counter
from pathlib import Path


CLASS_NAMES = (
    "cell phone",
    "cup",
    "keyboard",
    "mouse",
    "laptop",
    "book",
)
IMAGE_SUFFIXES = {".jpg", ".jpeg", ".png"}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--photo-data",
        type=Path,
        default=Path("/home/rambos/datasets/alertgateway_4k_photo_20260718/train_val_frozen"),
        help="frozen photo data root containing train/ and val/",
    )
    parser.add_argument(
        "--hard-train",
        type=Path,
        default=Path("/home/rambos/datasets/alertgateway_4k_refine/supplement_annotation"),
        help="manually reviewed video session to add to train",
    )
    parser.add_argument(
        "--hard-val",
        type=Path,
        default=Path("/home/rambos/datasets/alertgateway_4k_refine/annotation"),
        help="different manually reviewed video session to add to val",
    )
    parser.add_argument(
        "--final-test",
        type=Path,
        default=Path(
            "/home/rambos/datasets/alertgateway_4k_photo_20260718/"
            "final_test_annotation_20260719"
        ),
        help="frozen final-test root containing images/",
    )
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--copy-mode",
        choices=("hardlink", "copy"),
        default="hardlink",
        help="use hardlinks where possible to avoid duplicating image bytes",
    )
    return parser.parse_args()


def image_hash(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def collect_dataset(root: Path) -> list[tuple[str, Path, Path]]:
    image_dir = root / "images"
    label_dir = root / "labels"
    if not image_dir.is_dir() or not label_dir.is_dir():
        raise FileNotFoundError(f"dataset requires images/ and labels/: {root}")

    records: list[tuple[str, Path, Path]] = []
    seen: set[str] = set()
    for image_path in sorted(image_dir.iterdir()):
        if not image_path.is_file() or image_path.suffix.lower() not in IMAGE_SUFFIXES:
            continue
        stem = image_path.stem
        if stem in seen:
            raise ValueError(f"duplicate image stem in {image_dir}: {stem}")
        seen.add(stem)
        label_path = label_dir / f"{stem}.txt"
        if not label_path.is_file():
            raise FileNotFoundError(f"missing label for {image_path}: {label_path}")
        records.append((stem, image_path, label_path))

    label_stems = {path.stem for path in label_dir.glob("*.txt")}
    extra_labels = sorted(label_stems - seen)
    if extra_labels:
        raise ValueError(f"orphan labels in {label_dir}: {extra_labels[:5]}")
    if not records:
        raise ValueError(f"no images in {image_dir}")
    return records


def validate_labels(records: list[tuple[str, Path, Path]], source: Path) -> Counter[int]:
    counts: Counter[int] = Counter()
    for _, _, label_path in records:
        for line_no, line in enumerate(label_path.read_text(encoding="utf-8").splitlines(), 1):
            if not line.strip():
                continue
            fields = line.split()
            if len(fields) != 5:
                raise ValueError(f"{label_path}:{line_no}: expected 5 fields")
            class_id = int(fields[0])
            if not 0 <= class_id < len(CLASS_NAMES):
                raise ValueError(f"{label_path}:{line_no}: invalid class {class_id}")
            values = [float(value) for value in fields[1:]]
            if any(value < 0.0 or value > 1.0 for value in values):
                raise ValueError(f"{label_path}:{line_no}: coordinates out of range")
            if values[2] <= 0.0 or values[3] <= 0.0:
                raise ValueError(f"{label_path}:{line_no}: non-positive box size")
            counts[class_id] += 1
    return counts


def link_or_copy(source: Path, destination: Path, mode: str) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    if mode == "hardlink":
        try:
            os.link(source, destination)
            return
        except OSError:
            pass
    shutil.copy2(source, destination)


def copy_records(
    records: list[tuple[str, Path, Path]],
    split: str,
    source_name: str,
    output: Path,
    mode: str,
    manifest: csv.DictWriter,
    used_stems: set[str],
    final_hashes: set[str],
) -> tuple[int, Counter[int], set[str]]:
    image_out = output / split / "images"
    label_out = output / split / "labels"
    counts: Counter[int] = Counter()
    hashes: set[str] = set()
    empty_labels = 0

    for stem, image_path, label_path in records:
        if stem in used_stems:
            raise ValueError(f"duplicate stem across prepared splits: {stem}")
        used_stems.add(stem)
        digest = image_hash(image_path)
        if digest in final_hashes:
            raise ValueError(f"frozen final-test image reused by {image_path}")
        if digest in hashes:
            raise ValueError(f"duplicate image hash in prepared {split}: {image_path}")
        hashes.add(digest)
        label_counts = validate_labels([(stem, image_path, label_path)], image_path.parent)
        counts.update(label_counts)
        if not label_path.read_text(encoding="utf-8").strip():
            empty_labels += 1

        link_or_copy(image_path, image_out / image_path.name, mode)
        link_or_copy(label_path, label_out / label_path.name, mode)
        manifest.writerow(
            {
                "split": split,
                "source": source_name,
                "image": image_path.name,
                "sha256": digest,
                "boxes": sum(label_counts.values()),
            }
        )

    return empty_labels, counts, hashes


def main() -> int:
    args = parse_args()
    if args.out.exists() and any(args.out.iterdir()):
        raise FileExistsError(f"refusing to overwrite non-empty output: {args.out}")
    args.out.mkdir(parents=True, exist_ok=True)

    photo_train = collect_dataset(args.photo_data / "train")
    photo_val = collect_dataset(args.photo_data / "val")
    hard_train = collect_dataset(args.hard_train)
    hard_val = collect_dataset(args.hard_val)
    final_images = [
        path
        for path in (args.final_test / "images").iterdir()
        if path.is_file() and path.suffix.lower() in IMAGE_SUFFIXES
    ]
    if not final_images:
        raise ValueError(f"no final-test images in {args.final_test / 'images'}")
    final_hashes = {image_hash(path) for path in final_images}

    manifest_path = args.out / "manifest.csv"
    used_stems: set[str] = set()
    all_hashes: set[str] = set()
    split_counts: dict[str, Counter[int]] = {"train": Counter(), "val": Counter()}
    empty_by_split: dict[str, int] = {}
    with manifest_path.open("w", newline="", encoding="utf-8") as stream:
        manifest = csv.DictWriter(stream, fieldnames=("split", "source", "image", "sha256", "boxes"))
        manifest.writeheader()
        for split, source_name, records in (
            ("train", "photo_train", photo_train),
            ("train", "hard_train", hard_train),
            ("val", "photo_val", photo_val),
            ("val", "hard_val", hard_val),
        ):
            empty, counts, hashes = copy_records(
                records,
                split,
                source_name,
                args.out,
                args.copy_mode,
                manifest,
                used_stems,
                final_hashes,
            )
            empty_by_split[source_name] = empty
            split_counts[split].update(counts)
            if all_hashes.intersection(hashes):
                raise ValueError(f"image hash overlap within prepared data: {source_name}")
            all_hashes.update(hashes)

    data_path = args.out / "data.yaml"
    data_path.write_text(
        "path: " + str(args.out) + "\n"
        "train: train/images\n"
        "val: val/images\n"
        "names:\n"
        + "\n".join(f"  {index}: {name}" for index, name in enumerate(CLASS_NAMES))
        + "\n",
        encoding="utf-8",
    )

    print(f"output={args.out}")
    print(f"train_images={len(photo_train) + len(hard_train)}")
    print(f"val_images={len(photo_val) + len(hard_val)}")
    print(f"final_test_images={len(final_images)} frozen_hashes={len(final_hashes)}")
    for split in ("train", "val"):
        counts = split_counts[split]
        print(
            f"{split}_boxes={sum(counts.values())} class_boxes="
            + ",".join(str(counts[i]) for i in range(len(CLASS_NAMES)))
        )
    print(f"empty_labels=" + ",".join(f"{key}:{value}" for key, value in sorted(empty_by_split.items())))
    print(f"data_yaml={data_path}")
    print(f"manifest={manifest_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
