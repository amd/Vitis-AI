# Demo for the CPP VART ML API

You'll need `libopencv-dev`, then run `make`.

First, generate a snapshot for resnet50 with batch size 1 using VAISW compilation SW stack:

```
./docker/run.bash --acceptLicense -- /bin/bash -c "source npu_ip/settings.sh && cd examples/python_examples/batcher && VAISW_SNAPSHOT_DIRECTORY=IP ./run_classification.sh -b 1 -N 10"
```

This creates the "IP" folder, that's the snapshot you need to pass to the demo.

Demo usage:

```
DEMO --snapshot PATH [OPTION]...

Mandatory arguments:
  --snapshot PATH         path to the snapshot directory
                            multi-snapshot demos accept PATH[+PATH]...

Options:
  --batchSize BATCHSIZE   size of a batch of images to process, defaults to the snapshot batch size
  --channelOrder ORDER    expected channel order (e.g. BGR), defaults to BGR
  --imgPath PATH          a directory or an image file (repeatable)
                            directory: run on the first nbImages images
                            file:      run on the listed images (overrides nbImages)
                            omitted:   random data is used
  --goldFile PATH         path to the gold results file, if none given does not perform comparison
  --noGoldOutput          suppress per-image gold detail output
  --labels PATH           path to the labels file, defaults to './labels'
  --mean MEAN             per-channel pixel mean (space-separated), defaults to 0
  --nbImages N            number of images to process
  --network NETWORK       model name to display (NETWORK[+NETWORK]... for multi-snapshot demos)
  --resizeType TYPE [N]   resize algorithm and optional size, defaults to 'PanScan 224 224'
  --std STD               per-channel pixel standard deviation (space-separated), defaults to 255

Demo specific options:
  --nbThreads N           number of threads to use
  --dataFormat FORMAT     force native-format data transfer: 'native' (input and output), 'inNative'
                            or 'outNative'
  --forceInOutDdr IDs     ordered colon-separated DDR IDs for input and output buffers
  --forceInDdr IDs        ordered colon-separated DDR IDs for input buffers
  --forceOutDdr IDs       ordered colon-separated DDR IDs for output buffers
  --fpgaArch ARCH         FPGA architecture for native-format layout, defaults to 'aieml'
  --noFpsProgress         suppress FPS progress display during inference
  --repeat N              repeat the image set N times (for profiling), defaults to 1
  --useExternalQuant      apply app-level (un)quantization around VART ML calls
  --useOnnxSubgraphs      execute ONNX nodes of the model (default: NPU only)
  --useSnapshotGold       use the snapshot's built-in gold files for validation
```

The supported image formats are OpenCV's supported image formats.

DEMO can be one of those:

* `callback_demo`: submits all batches asynchronously, compares gold results in callbacks, then waits for all callbacks to finish.
* `async_demo`: demo using the thread safe calls, using a pool of thread for the execution.
* `hot_swap_demo`: demo re-creating a runner several times, checking that DDR usage and IO buffer addresses stay stable.
* `multi_models_demo`: demo showing multiple models execution (not yet supported by compilation SW stack).
* `multi_threads_demo`: demo creating and running multiple runners in different threads.
* `multi_threads_perf_demo`: like `multi_threads_demo`, but the runners and buffers are prepared in the main thread, so the threads only run inference.
* `simple_demo`: demo using the low level C API.
* `vart_ml_demo`: demo using the vart::Runner API. This supports also multiple models.

For example, run classification with a completion callback:

```sh
./callback_demo --snapshot /path/to/snapshot --imgPath /path/to/images \
  --goldFile /path/to/gold.txt --labels /path/to/labels --batchSize 1 --nbImages 100
```

Use the resize, channel order, mean, and standard deviation options required by the model,
just as for `simple_demo`. Without images, the demo uses random input and skips gold comparison.
