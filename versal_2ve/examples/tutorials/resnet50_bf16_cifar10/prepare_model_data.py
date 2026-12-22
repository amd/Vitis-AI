#Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#SPDX-License-Identifier: MIT

"""Download the CIFAR-10 dataset and export the CIFAR-10 ResNet-50 to ONNX.

The dataset is fetched from https://www.cs.toronto.edu/~kriz/cifar.html and
extracted into ``data/``. The CIFAR-10 trained weights shipped with this
tutorial (``models/resnet_trained_for_cifar10.pt``, stored with Git LFS) are
loaded into the ResNet-50 architecture and exported to
``models/resnet_trained_for_cifar10.onnx``.

Pass ``--train`` (optionally with ``--num_epochs N``, default 1) to train the
model yourself from randomly initialized weights instead of using the provided
weights. This overwrites ``models/resnet_trained_for_cifar10.pt``.
"""

import argparse
import random
import shutil
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

import torch
import torch.nn as nn
import torchvision
from torchvision import transforms

from resnet_utils import get_directories, load_resnet_model

CIFAR10_PYTHON_URL = "https://www.cs.toronto.edu/~kriz/cifar-10-python.tar.gz"
CIFAR10_BINARY_URL = "https://www.cs.toronto.edu/~kriz/cifar-10-binary.tar.gz"

WEIGHTS_FILE = "resnet_trained_for_cifar10.pt"
LFS_POINTER_PREFIX = b"version https://git-lfs.github.com/spec/"


def get_args():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--train",
        action="store_true",
        help="train the model from randomly initialized weights instead of "
        f"loading models/{WEIGHTS_FILE} (overwrites that file)",
    )
    parser.add_argument(
        "--num_epochs",
        type=int,
        default=1,
        help="number of training epochs used with --train (must be > 0, default: 1)",
    )
    parser.add_argument(
        "--binary-data",
        action="store_true",
        help="also download the CIFAR-10 binary archive (used by C++ flows)",
    )
    args = parser.parse_args()
    if args.train and args.num_epochs <= 0:
        parser.error(f"--num_epochs must be > 0 when --train is used (got {args.num_epochs})")
    return args


def download_progress(block_num, block_size, total_size):
    downloaded = block_num * block_size
    if total_size > 0:
        percent = min(100.0, downloaded * 100.0 / total_size)
        sys.stdout.write(f"\r  {percent:5.1f}% ({downloaded // (1024 * 1024)} MB)")
        sys.stdout.flush()
        if downloaded >= total_size:
            sys.stdout.write("\n")


# (url, archive name, extracted directory, files that must exist when complete)
CIFAR10_PYTHON = (
    CIFAR10_PYTHON_URL,
    "cifar-10-python.tar.gz",
    "cifar-10-batches-py",
    [f"data_batch_{i}" for i in range(1, 6)] + ["test_batch", "batches.meta"],
)
CIFAR10_BINARY = (
    CIFAR10_BINARY_URL,
    "cifar-10-binary.tar.gz",
    "cifar-10-batches-bin",
    [f"data_batch_{i}.bin" for i in range(1, 6)] + ["test_batch.bin", "batches.meta.txt"],
)


def _is_complete(extracted_dir, expected_files):
    return extracted_dir.is_dir() and all(
        (extracted_dir / name).is_file() for name in expected_files
    )


def _archive_is_valid(path):
    """Read the whole archive: tarfile.is_tarfile() only checks the header and
    accepts a truncated download."""
    try:
        with tarfile.open(path) as f:
            f.getmembers()
        return True
    except (tarfile.TarError, EOFError, OSError):
        return False


def _download(url, path):
    # Download to a .part file and rename it only when complete, so an
    # interrupted download never leaves a truncated archive under the final name.
    part = path.with_name(path.name + ".part")
    part.unlink(missing_ok=True)
    print(f"Downloading {path.name}...")
    urllib.request.urlretrieve(url, part, reporthook=download_progress)
    part.replace(path)


def download_data(data_dir, binary_data=False):
    datasets = [CIFAR10_PYTHON] + ([CIFAR10_BINARY] if binary_data else [])

    for url, archive_name, extracted_name, expected_files in datasets:
        extracted = data_dir / extracted_name
        if _is_complete(extracted, expected_files):
            print(f"CIFAR-10 data already exists in {extracted_name}, skipping download.")
            continue

        archive = data_dir / archive_name
        if archive.exists() and not _archive_is_valid(archive):
            print(f"{archive_name} is incomplete or corrupted, re-downloading...")
            archive.unlink()
        if not archive.exists():
            _download(url, archive)
            if not _archive_is_valid(archive):
                archive.unlink()
                sys.exit(f"ERROR: downloaded {archive_name} is corrupted; please run the script again.")

        # Extract into a temporary directory and move the result into place, so
        # an interrupted extraction never leaves a partial dataset directory.
        print(f"Extracting {archive_name}...")
        with tempfile.TemporaryDirectory(dir=data_dir, prefix=".extract-") as tmp:
            with tarfile.open(archive) as f:
                f.extractall(tmp, filter="data")
            if extracted.exists():
                shutil.rmtree(extracted)
            (Path(tmp) / extracted_name).replace(extracted)


# For updating learning rate
def update_lr(optimizer, lr):
    for param_group in optimizer.param_groups:
        param_group["lr"] = lr


def train_model(num_epochs, models_dir, data_dir):
    # seed everything to 0
    random.seed(0)
    torch.manual_seed(0)
    torch.cuda.manual_seed(0)

    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    learning_rate = 0.001

    # Image preprocessing modules
    transform = transforms.Compose(
        [
            transforms.Pad(4),
            transforms.RandomHorizontalFlip(),
            transforms.RandomCrop(32),
            transforms.ToTensor(),
        ]
    )

    # CIFAR-10 dataset
    train_dataset = torchvision.datasets.CIFAR10(
        root=str(data_dir), train=True, transform=transform, download=False
    )
    test_dataset = torchvision.datasets.CIFAR10(
        root=str(data_dir), train=False, transform=transforms.ToTensor(), download=False
    )

    # Data loader
    train_loader = torch.utils.data.DataLoader(
        dataset=train_dataset, batch_size=100, shuffle=True
    )
    test_loader = torch.utils.data.DataLoader(
        dataset=test_dataset, batch_size=100, shuffle=False
    )

    model = load_resnet_model().to(device)

    # Loss and optimizer
    criterion = nn.CrossEntropyLoss()
    optimizer = torch.optim.Adam(model.parameters(), lr=learning_rate)

    # Train the model
    total_step = len(train_loader)
    curr_lr = learning_rate
    for epoch in range(num_epochs):
        for i, (images, labels) in enumerate(train_loader):
            images = images.to(device)
            labels = labels.to(device)
            # Forward pass
            outputs = model(images)
            loss = criterion(outputs, labels)
            # Backward and optimize
            optimizer.zero_grad()
            loss.backward()
            optimizer.step()
            if (i + 1) % 100 == 0:
                print(
                    "Epoch [{}/{}], Step [{}/{}] Loss: {:.4f}".format(
                        epoch + 1, num_epochs, i + 1, total_step, loss.item()
                    )
                )
        # Decay learning rate
        if (epoch + 1) % 20 == 0:
            curr_lr /= 3
            update_lr(optimizer, curr_lr)

    # Test the model
    model.eval()
    with torch.no_grad():
        correct = 0
        total = 0
        for images, labels in test_loader:
            images = images.to(device)
            labels = labels.to(device)
            outputs = model(images)
            _, predicted = torch.max(outputs.data, 1)
            total += labels.size(0)
            correct += (predicted == labels).sum().item()
        print(
            "Accuracy of the model on the test images: {} %".format(
                100 * correct / total
            )
        )

    # Save the model weights
    model.to("cpu")
    torch.save(model.state_dict(), str(models_dir / WEIGHTS_FILE))
    return model


def check_weights_file(weights):
    """Fail with an actionable message if the weights are missing or are an
    un-fetched Git LFS pointer instead of the real checkpoint."""
    if not weights.exists():
        sys.exit(
            f"ERROR: {weights} not found.\n"
            "Fetch it with 'git lfs pull', or train the model yourself with\n"
            "  python3 prepare_model_data.py --train --num_epochs <N>"
        )
    with open(weights, "rb") as f:
        head = f.read(len(LFS_POINTER_PREFIX))
    if head == LFS_POINTER_PREFIX:
        sys.exit(
            f"ERROR: {weights} is a Git LFS pointer file, not the model weights.\n"
            "The repository was cloned without Git LFS (or the LFS object was not\n"
            "downloaded). Install Git LFS and fetch the weights from the repository root:\n"
            "  git lfs install\n"
            "  git lfs pull --include \"versal_2ve/examples/tutorials/resnet50_bf16_cifar10/models/*.pt\"\n"
            "Alternatively, train the model from randomly initialized weights with\n"
            "  python3 prepare_model_data.py --train --num_epochs <N>"
        )


def load_trained_model(models_dir):
    model = load_resnet_model()
    weights = models_dir / WEIGHTS_FILE
    check_weights_file(weights)
    # weights_only=True: the checkpoint is a plain state_dict, no pickled code.
    model.load_state_dict(torch.load(str(weights), map_location="cpu", weights_only=True))
    return model


def export_to_onnx(model, models_dir):
    model.to("cpu")
    model.eval()
    dummy_inputs = torch.randn(1, 3, 32, 32)
    onnx_model_path = str(models_dir / "resnet_trained_for_cifar10.onnx")
    # dynamo=False selects the TorchScript-based exporter, the default before
    # PyTorch 2.9. It needs only the onnx package and honors opset_version. The
    # newer default exporter also needs onnxscript, ignores opset_version=17
    # and stores the weights in a separate .onnx.data file.
    torch.onnx.export(
        model,
        dummy_inputs,
        onnx_model_path,
        dynamo=False,
        export_params=True,
        opset_version=17,
        input_names=["input"],
        output_names=["output"],
        dynamic_axes={"input": {0: "batch_size"}, "output": {0: "batch_size"}},
    )
    return onnx_model_path


def main():
    _, models_dir, data_dir, _ = get_directories()
    args = get_args()

    download_data(data_dir, args.binary_data)

    if args.train:
        model = train_model(args.num_epochs, models_dir, data_dir)
    else:
        model = load_trained_model(models_dir)

    onnx_model_path = export_to_onnx(model, models_dir)
    print(f"Model exported successfully to: {onnx_model_path}")


if __name__ == "__main__":
    main()
