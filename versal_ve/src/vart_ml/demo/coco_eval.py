#!/usr/bin/env python3

# Copyright 2026 Advanced Micro Devices Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

"""Compute COCO accuracy metrics for a detection results JSON file.

The results file uses the standard COCO results format: a list of
{"image_id": int, "category_id": int, "bbox": [x, y, w, h], "score": float}.
Only images present in the results are evaluated.
"""

import argparse
import json
import os
import sys

from pycocotools.coco import COCO
from pycocotools.cocoeval import COCOeval

STAT_NAMES = [
    "AP@[.50:.95]",
    "AP@.50",
    "AP@.75",
    "AP small",
    "AP medium",
    "AP large",
    "AR@1",
    "AR@10",
    "AR@100",
    "AR small",
    "AR medium",
    "AR large",
]


def print_per_class(coco_gt, coco_eval):
    """Print AP@[.50:.95] and AP@.50 of each category, over all areas and maxDets=100."""
    precision = coco_eval.eval["precision"]  # [IoU thresholds, recall, categories, areas, maxDets]

    instances = {}
    for img_id in coco_eval.params.imgIds:
        for ann in coco_gt.imgToAnns[img_id]:
            if not ann.get("iscrowd", 0):
                instances[ann["category_id"]] = instances.get(ann["category_id"], 0) + 1

    print(f"\n{'class':>20} {'instances':>10} {'AP@[.50:.95]':>13} {'AP@.50':>8}")
    for k, cat_id in enumerate(coco_eval.params.catIds):
        if cat_id not in instances:
            continue
        name = coco_gt.cats[cat_id]["name"]

        p = precision[:, :, k, 0, -1]
        ap = p[p > -1].mean() if (p > -1).any() else 0.0
        p50 = precision[0, :, k, 0, -1]
        ap50 = p50[p50 > -1].mean() if (p50 > -1).any() else 0.0
        print(f"{name:>20} {instances[cat_id]:>10} {ap:>13.3f} {ap50:>8.3f}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("results", help="Detection results JSON file (COCO results format)")
    parser.add_argument("coco_dir", help="COCO dataset root")
    parser.add_argument("--split", default="val2017", help="Dataset split (default: val2017)")
    parser.add_argument("--iouType", default="bbox", choices=["bbox", "segm", "keypoints"])
    parser.add_argument(
        "--classes",
        help="Only score these classes, as comma-separated 80-class indices (e.g. 0,5 for person and bus)",
    )
    args = parser.parse_args()

    ann_name = "person_keypoints" if args.iouType == "keypoints" else "instances"
    ann_file = os.path.join(args.coco_dir, "annotations", f"{ann_name}_{args.split}.json")

    with open(args.results) as f:
        results = json.load(f)
    if not results:
        sys.exit(f"No detections in {args.results}")

    coco_gt = COCO(ann_file)
    coco_dt = coco_gt.loadRes(results)

    unknown = sorted({r["category_id"] for r in results} - set(coco_gt.cats))
    if unknown:
        count = sum(r["category_id"] in unknown for r in results)
        print(
            f"WARNING: {count} detections have category ids {unknown} that are not in {ann_file}: they are ignored"
        )

    coco_eval = COCOeval(coco_gt, coco_dt, args.iouType)
    coco_eval.params.imgIds = sorted({r["image_id"] for r in results})
    if args.classes:
        cat_ids = sorted(coco_gt.cats)
        coco_eval.params.catIds = [cat_ids[int(c)] for c in args.classes.split(",")]
    coco_eval.evaluate()
    coco_eval.accumulate()
    coco_eval.summarize()
    print_per_class(coco_gt, coco_eval)

    print(f"\nEvaluated on {len(coco_eval.params.imgIds)} images")
    print(json.dumps(dict(zip(STAT_NAMES, coco_eval.stats.tolist())), indent=2))


if __name__ == "__main__":
    main()
