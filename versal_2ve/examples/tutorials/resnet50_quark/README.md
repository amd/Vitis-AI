<table class="sphinxhide" width="100%">
 <tr width="100%">
    <td align="center"><img src="https://raw.githubusercontent.com/Xilinx/Image-Collateral/main/xilinx-logo.png" width="30%"/><h1>Vitis AI Development</h1>
    </td>
 </tr>
</table>

# ResNet50 INT8 Quantization with AMD Quark and Inference

## Introduction

The `Model Quantization` section in the Vitis AI User Guide for Versal AI Edge Series Gen 2 provides an overview of quantization for Versal AI Edge Series Gen 2 devices using the AMD Quark tool.

This tutorial demonstrates how to perform INT8 quantization with AMD Quark and how to deploy the resulting INT8 model on the **AMD Versal AI Edge Series Gen 2 VEK385 Evaluation Kit** using the Vitis AI workflow.

For BF16 quantization, it is not necessary to invoke Quark explicitly. The Vitis AI compiler automatically converts FP32 models to BF16 during the compilation process.

In addition, this tutorial includes scripts for evaluating model accuracy on both CPU and NPU using the ImageNet dataset.

## Requirements

To build the example and deploy it on board, the following software and hardware are required:

* Vitis AI Docker for Versal AI Edge Series Gen 2:
    * Instructions for installation and startup are in the Vitis AI User Guide for Versal AI Edge Series Gen 2.
* VEK385 evaluation kit:
    * Setup instructions are available in the Vitis AI User Guide for Versal AI Edge Series Gen 2.
* Internet access:
    * Necessary for downloading resources.
    * Get the tutorial repository
* AIE-ML_v2 license file:
    * For license file, follow instructions in the Vitis AI User Guide for Versal AI Edge Series Gen 2.

## Prepare and Run Docker

Before starting Docker, get the tutorial repository and download the ONNX model:

```
cd resnet50_quark
wget -P models https://huggingface.co/onnxmodelzoo/resnet50-v1-12/resolve/main/resnet50-v1-12.onnx
```

Adjust the access permissions of the working directories on the host machine:

```
chmod -R a+w <path/to/resnet50_quark>
```

Refer to the [Vitis AI User Guide for Versal AI Edge Series Gen 2](https://vitisai.docs.amd.com/projects/gen2/en/latest/docs/setup_and_installation/docker-setup.html) to load and start docker:

```
docker run -it --network host \
  -v /path/to/your/license:/usr/licenses \
  -v /<host_path>:/<path_in_docker> \
  --rm <REPOSITORY>:<TAG> "bash"
```

## Evaluate the Float Model Accuracy with ImageNet Dataset

Evaluate the float model accuracy before quantization and deployment:

1. Download the ImageNet 2012 validation images (50000 images) from https://www.image-net.org/download

In this tutorial, the validation images are placed in the folder `../datasets/imagenet-1k/val_data/` relative to the working directory.

2. Evaluate the float ONNX model accuracy with the ImageNet dataset (running inside the docker):

```
python3 evaluate.py --model models/resnet50-v1-12.onnx --data ../datasets/imagenet-1k/val_data/ --target=cpu
```

Example output:

```
===== Evaluation Result =====
Top-1 Accuracy: 74.11%
Top-5 Accuracy: 91.72%
```

This result matches the accuracy number in the model zoo - https://huggingface.co/onnxmodelzoo/resnet50-v1-12

## Quantize the ONNX Model 

The following steps outline the process for quantizing the ResNet50 ONNX model.

Vitis AI 6.4 Docker image no longer includes OpenCV (cv2). Install it inside the container before quantizing:

```
python3 -m pip install opencv-python-headless
```

1. Run Quark Quantizer

Inside the docker, run quantization. Use `--calib_data` to specify the folder of calibration images (PNG or JPG, default: `calib_data`):

```
python3 quantize.py --calib_data <path/to/calib_data>
```

Example output:

```
┏━━━━━━━━━━━━━━━━━━━━━━┳━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┓
┃ Op Type              ┃ Float Model                          ┃
┡━━━━━━━━━━━━━━━━━━━━━━╇━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┩
│ Conv                 │ 53                                   │
│ BatchNormalization   │ 53                                   │
│ Relu                 │ 49                                   │
│ MaxPool              │ 1                                    │
│ Add                  │ 16                                   │
│ GlobalAveragePool    │ 1                                    │
│ Flatten              │ 1                                    │
│ Gemm                 │ 1                                    │
├──────────────────────┼──────────────────────────────────────┤
│ Quantized model path │ models/resnet50-v1-12_quantized.onnx │
└──────────────────────┴──────────────────────────────────────┘

┏━━━━━━━━━━━━━━━━━━━┳━━━━━━━━━━━━┳━━━━━━━━━━┳━━━━━━━━━━┓
┃ Op Type           ┃ Activation ┃ Weights  ┃ Bias     ┃
┡━━━━━━━━━━━━━━━━━━━╇━━━━━━━━━━━━╇━━━━━━━━━━╇━━━━━━━━━━┩
│ Conv              │ INT8(53)   │ INT8(53) │ INT8(53) │
│ Relu              │ INT8(49)   │          │          │
│ MaxPool           │ INT8(1)    │          │          │
│ Add               │ INT8(16)   │          │          │
│ GlobalAveragePool │ INT8(1)    │          │          │
│ Flatten           │ INT8(1)    │          │          │
│ Gemm              │ INT8(1)    │ INT8(1)  │ INT8(1)  │
└───────────────────┴────────────┴──────────┴──────────┘
```

The output quantized model is saved to `models/resnet50-v1-12_quantized.onnx`. 

* The first table lists the number of each operator type in the original float model (resnet50-v1-12). For example, there are 53 convolution layers, 53 batch normalization layers, and 49 ReLU activations.

* The second table shows the quantization status of each operator in the INT8 model (resnet50-v1-12_quantized.onnx). For instance, all 53 convolution layers have their activations, weights, and biases quantized to INT8. ReLU layers only have activations quantized because they do not have weights or biases.

* Some operators are missing from the quantization table; this usually happens because they have been fused with other layers (e.g., Conv + BatchNorm) during optimization.

Overall, the tables help verify that compute-heavy layers like Conv and Gemm are fully quantized, while the remaining operators are quantized as appropriate, ensuring proper layer-wise INT8 coverage.

## Evaluate the Quantized Model

After quantizing your model with Quark, it's important to verify that the quantization process hasn't significantly degraded model accuracy. 

```
python3 evaluate.py --model models/resnet50-v1-12_quantized.onnx --data ../datasets/imagenet-1k/val_data/ --target=cpu
```

Example output:

```
===== Evaluation Result =====
Top-1 Accuracy: 73.73%
Top-5 Accuracy: 91.53%
```

There is a slight accuracy drop after quantization, which is within the expected range.

Next, proceed to the Vitis AI compilation step.

## Compile and Deploy the Quantized Model

1. Compile the Quantized Model in Vitis AI

Inside the docker, run Vitis AI compilation with the following command:

```
python3 compile.py
```

It takes time to compile the model. After compilation you get the following output:

```
subpartition path = resnet50-v1-12_quantized/vaiml_par_0/0
INFO: [VAIP-VAIML-PASS] No. of Operators :
INFO:  VAIML     491
INFO: [VAIP-VAIML-PASS] No. of Subgraphs :
INFO:    NPU     1
```

You can get more details about the compilation results by displaying the content of ``resnet50-v1-12_quantized/final-vaiml-pass-summary.txt`` :

```
--------- Final Summary of VAIML Pass ----------
OS: Linux X64
Model: ....../resnet50-v1-12_quantized.onnx
Model signature: ......

Compiler Information
  Target Device: ve2 (part number: xc2ve3858)
  Device Data Type: int8
  Flow: default
  Version: VAIP ......
  FlexML Version: rai_*_* (hash: ......, built: 2026-**-**-**:**:**)
  Overlay: aie2_6x4x4.yaml
  NPU Frequency: 1267 MHz
  AIE Single Core Compiler: peano
  Recipes: mlopslib
  DP size: 1
  TP size: 6
  Optimize Level: 2
  Preferred Data Storage: auto
  Threshold GOPs Percent: 20
  Logging Level: info
  ai_analyzer_profiling: false
  ai_analyzer_enhanced_profiling: false
  Preemption: disabled
  Model data type: int8 quantized

Quantization Information
  Tool: quark.onnx
  ONNX Inference Tool: onnxruntime.quant
  Quark Opset: 1
Number of operators in the model: 493
GOPs of the model: 8.09912
Number of operators supported by VAIML: 491 (99.594%)
GOPs supported by VAIML: 8.099 (99.993%)
Number of subgraphs supported by VAIML: 1
Number of operators offloaded by VAIML: 491 (99.594%)
GOPs offloaded by VAIML: 8.099 (99.993%)
Number of subgraphs offloaded by VAIML: 1
Number of partitions offloaded to NPU: 1
Number of partitions executed on CPU: 0
Number of subgraphs with compilation errors (fall back to CPU): 0
Number of subgraphs below 20% GOPs threshold (fall back to CPU): 0
Number of subgraphs above max number of subgraphs allowed(7): 0 (fall back to CPU)
Stats for offloaded subgraphs
Subgraph vaiml_par_0 stats: 
    Type: npu
    Operators: 491 (99.594%)
    GOPs : 8.099 (99.993%)  OPs: 8,098,515,216
    int8 ops %: 95.538
```

## Evaluation between CPU and NPU inferences

Refer to Vitis AI User Guide for Versal AI Edge Series Gen 2, set up the VEK385 evaluation kit. Evaluate the quantized int8 model accuracy on NPU with the ImageNet dataset (running on the board):

```
python3 -m pip install pillow tqdm torch torchvision
python3 evaluate.py --model models/resnet50-v1-12_quantized.onnx --data ../datasets/imagenet-1k/val_data/ --target=npu --cache_key resnet50-v1-12_quantized
```

Example output:

```
===== Evaluation Result =====
Top-1 Accuracy: 73.62%
Top-5 Accuracy: 91.52%
```

The NPU inference results closely match the CPU results, with virtually identical Top-1 and Top-5 accuracies.

## Accuracy Summary:

The table below compares model accuracy across data types and platforms:

| Platform & Data Type | Accuracy (Top1) | Accuracy (Top5)| 
|----------------------|----------------:|---------------:|
| CPU FP32             | 74.11%          | 91.72%         |
| CPU INT8             | 73.73%          | 91.53%         |
| NPU INT8             | 73.62%          | 91.52%         |

## Optional: Quantization Using Random Data

To use random data rather than calibration images, replace ``quantize.py`` with:

```
import os
import cv2
import numpy as np
from torchvision import transforms

from quark.onnx.quantization.config import Config, get_default_config
from quark.onnx import ModelQuantizer
from onnxruntime.quantization import QuantType

quant_config = get_default_config("VINT8")
quant_config.extra_options["Int32Bias"] = False
quant_config.enable_npu_cnn = True
quant_config.extra_options['UseRandomData'] = True

# Set up quantization with a specified configuration
quantization_config = Config(global_quant_config=quant_config)
quantizer = ModelQuantizer(quantization_config)
float_model_path = "models/resnet50-v1-12.onnx"
quantized_model_path = "models/resnet50-v1-12_quantized.onnx"
# Quantize the ONNX model and save to specified path
quantizer.quantize_model(float_model_path, quantized_model_path, calibration_data_reader=None)
```

Execute:

```
python3 quantize.py
```

Other steps remain same for quantization with calibration data or random data.

For more information about Quark quantization, please refer to https://quark.docs.amd.com/latest/

## Summary

By completing this tutorial, you learned:

1. INT8 quantization workflow with AMD Quark.

2. The compilation and deployment of Vitis AI quantized model on the board.

3. End-to-End evaluation of model accuracy with ImageNet dataset.

<p class="sphinxhide" align="center"><sub>Copyright © 2024–2026 Advanced Micro Devices, Inc.</sub></p>

<p class="sphinxhide" align="center"><sup><a href="https://www.amd.com/en/corporate/copyright">Terms and Conditions</a></sup></p>
