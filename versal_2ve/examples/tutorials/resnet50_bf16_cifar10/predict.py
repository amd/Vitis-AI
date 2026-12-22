#!/bin/python3
#Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#SPDX-License-Identifier: MIT

import argparse
import pathlib
import tempfile

import numpy as np
import onnxruntime
from PIL import Image
from torchvision.datasets import CIFAR10

from resnet_utils import get_directories


def writable_dir(value):
    """Create the directory if needed and check that a file can be written to it.

    A real write is attempted because os.access() is not reliable on network
    file systems, for example an NFS share mounted on the board.
    """
    path = pathlib.Path(value).resolve()
    try:
        path.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryFile(dir=path):
            pass
    except OSError as e:
        raise argparse.ArgumentTypeError(f"cannot write to directory {path}: {e}")
    return path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--ep",
        type=str,
        default="cpu",
        choices=["cpu", "npu"],
        help="EP backend selection",
    )
    parser.add_argument("--num-images", type=int, default=10)
    parser.add_argument(
        "--save-images",
        type=writable_dir,
        metavar="DIR",
        help="also save the classified images as PNG files to DIR "
        "(created if missing, must be writable)",
    )
    opt = parser.parse_args()

    _, models_dir, data_dir, cache_dir = get_directories()
    onnx_model_path = str(models_dir / "resnet_trained_for_cifar10.onnx")
    config_file = "vitisai_config.json"
    cache_key = pathlib.Path(onnx_model_path).stem

    # default provider is CPUExecutionProvider
    providers = ["CPUExecutionProvider"]
    provider_options_dict = {}

    # NPU/CPU setup
    if opt.ep == "npu":
        print("execution started on NPU")
        providers = ["VitisAIExecutionProvider"]
        provider_options_dict = {
            "config_file": config_file,
            "cache_dir": str(cache_dir),
            "cache_key": cache_key,
            "target": "VAIML",
        }
    else:
        print("execution started on CPU")

    # Create session options
    session_options = onnxruntime.SessionOptions()
    session_options.log_severity_level = 3  # 0=Verbose, 1=Info, 2=Warning, 3=Error, 4=Fatal

    session = onnxruntime.InferenceSession(
        onnx_model_path,
        sess_options=session_options,
        providers=providers,
        provider_options=[provider_options_dict],
    )

    dataset = CIFAR10(root=str(data_dir), train=False, download=False)
    images = dataset.data
    labels = np.array(dataset.targets)
    label_names = dataset.classes

    correct = 0
    for i in range(0, opt.num_images):
        image = Image.fromarray(images[i]).convert("RGB")
        if opt.save_images:
            image.save(str(opt.save_images / f"image_{i}.png"))
        # Resize the image to match the input size expected by the model
        image = image.resize((32, 32))
        image_array = np.array(image).astype(np.float32)
        image_array = image_array / 255

        # Reshape the array to match the input shape expected by the model
        image_array = np.transpose(image_array, (2, 0, 1))

        # Add a batch dimension to the input image
        input_data = np.expand_dims(image_array, axis=0)

        # Run the model
        outputs = session.run(None, {"input": input_data})

        # Process the outputs
        predicted_class = int(np.argmax(outputs[0]))
        predicted_label = label_names[predicted_class]
        label = label_names[labels[i]]
        correct += int(predicted_class == labels[i])

        print(f"Image {i}: Actual Label {label}, Predicted Label {predicted_label}")

    print(
        f"Top-1 accuracy on {opt.num_images} images: "
        f"{100.0 * correct / opt.num_images:.2f}% ({correct}/{opt.num_images})"
    )


if __name__ == "__main__":
    main()
