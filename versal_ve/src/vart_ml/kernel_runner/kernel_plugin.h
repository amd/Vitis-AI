/**
 * @file kernel_plugin.h
 *
 * @copyright Copyright 2026 Advanced Micro Devices Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Internal to libkernel_runner (not installed): the plain-C contract between
 * kernel_runner.cpp and the kernels. It defines the tensor descriptors a
 * kernel receives, the entry points every kernel provides, and how a kernel
 * registers them; kernel_runner.cpp dispatches to them by the "kernel" name of
 * the node's sidecar.
 *
 * Adding a kernel: create kernel_runner/kernels/<kernel>/ with its sources and a
 * module.mk, and end its C file with
 *
 *   REGISTER_KERNEL(<kernel>, <init_fn>, <run_fn>, <release_fn>, <KERNEL_FLAG_*>);
 *
 * No shared file changes: the kernel registers itself when the library loads.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/**
	 * Element types: one value per vart::DataType, never merged. Each kernel
	 * decides which it accepts. New values are appended, so existing ones keep
	 * their numbers.
	 */
	enum kernel_dtype
	{
		KERNEL_DT_UNKNOWN = 0,
		KERNEL_DT_INT8,
		KERNEL_DT_UINT8,
		KERNEL_DT_INT16,
		KERNEL_DT_UINT16,
		KERNEL_DT_INT32,
		KERNEL_DT_UINT32,
		KERNEL_DT_INT64,
		KERNEL_DT_FLOAT32,
		KERNEL_DT_FP16,
		KERNEL_DT_BF16,
		KERNEL_DT_BOOLEAN,
		KERNEL_DT_UINT64
	};

	/**
	 * Physical layout of the buffer handed to a kernel: one value per
	 * vart::MemoryLayout, never merged, even when two layouts look alike. Each
	 * kernel decides which it accepts. New values are appended, so existing
	 * ones keep their numbers.
	 */
	enum kernel_layout
	{
		KERNEL_LAYOUT_UNKNOWN = 0,
		KERNEL_LAYOUT_NHWC,
		KERNEL_LAYOUT_NCHW,
		KERNEL_LAYOUT_NHWC4,
		KERNEL_LAYOUT_NHWC8,
		KERNEL_LAYOUT_NC4HW4,
		KERNEL_LAYOUT_NC8HW8,
		KERNEL_LAYOUT_NHW16C4WC,
		KERNEL_LAYOUT_NHW16WC4C,
		KERNEL_LAYOUT_NH2HWC4C,
		KERNEL_LAYOUT_NH2C4HWC,
		KERNEL_LAYOUT_NC,
		KERNEL_LAYOUT_NCH,
		KERNEL_LAYOUT_NHC,
		KERNEL_LAYOUT_NHW,
		KERNEL_LAYOUT_NWC,
		KERNEL_LAYOUT_NCHWC4,
		KERNEL_LAYOUT_NCHWC8,
		KERNEL_LAYOUT_NCC4HW,
		KERNEL_LAYOUT_NCC8HW,
		KERNEL_LAYOUT_HCWNC4,
		KERNEL_LAYOUT_HCWNC8,
		KERNEL_LAYOUT_HCWNC16,
		KERNEL_LAYOUT_GENERIC /* the order is in memory_layout_order, which kernels do not get */
	};

	/** One subgraph input or output. Buffers are owned by the runtime. */
	struct kernel_tensor_info
	{
		const char*    name;
		void*          data;
		int            dtype; /**< enum kernel_dtype */
		int            ndim;
		const int64_t* shape;         /**< logical shape expected by the CPU subgraph */
		size_t         size_in_bytes; /**< logical bytes for one batch element */

		/*
		 * Physical storage produced/consumed by the adjacent NPU node. This can
		 * differ from the logical tensor on Ultrascale and AIE1, where feature
		 * maps use a blocked DDR64 layout. data points at this representation.
		 */
		int            storage_layout; /**< enum kernel_layout */
		int            storage_ndim;
		const int64_t* storage_shape;
		size_t         storage_size_in_bytes; /**< bytes described by storage_shape for one batch element
		                                           (hw size_in_bytes); excludes trailing allocation padding */
		int xrt_bo;                           /**< 1 when data points to uncached XRT_BO memory */

		/*
		 * Where each image of the call is when the images are separate buffers
		 * rather than one contiguous batch: image b at images[b]. NULL when the
		 * batch is contiguous, image b then being data + b * the per-image
		 * size. Only ever set for a kernel registered with
		 * KERNEL_FLAG_IMAGES_APART; data is then images[0].
		 */
		void* const* images;
	};

	/*
	 * Every kernel provides three C entry points, usually static and named
	 * after the kernel (e.g. yolov8_tail_plugin_init/run/release), and hands
	 * them to REGISTER_KERNEL below:
	 *
	 *   int  <kernel>_init(const char* node_dir, size_t batch_size,
	 *                      const struct kernel_tensor_info* inputs,  size_t n_in,
	 *                      const struct kernel_tensor_info* outputs, size_t n_out,
	 *                      void** ctx_out);
	 *     One-off setup: shape validation, lookup tables, scratch allocation.
	 *     node_dir holds the node's artifacts, including the sidecar. Data
	 *     pointers in the descriptors are NOT valid yet. Returns 0 on success;
	 *     non-zero declines the node, so a kernel must reject anything it
	 *     cannot handle exactly.
	 *
	 *   int  <kernel>_run(void* ctx, size_t batch_size,
	 *                     const struct kernel_tensor_info* inputs,  size_t n_in,
	 *                     const struct kernel_tensor_info* outputs, size_t n_out);
	 *     Executes the subgraph on the first batch_size images of the buffers
	 *     (at most the batch size given to <kernel>_init: a run can carry fewer
	 *     images than the batch size). Must be re-entrant across threads
	 *     sharing a context. Returns 0 on success.
	 *
	 *   void <kernel>_release(void* ctx);
	 *     Releases everything allocated by <kernel>_init.
	 */

	typedef int (*kernel_init_fn)(const char*                      node_dir,
	                              size_t                           batch_size,
	                              const struct kernel_tensor_info* inputs,
	                              size_t                           n_in,
	                              const struct kernel_tensor_info* outputs,
	                              size_t                           n_out,
	                              void**                           ctx_out);

	typedef int (*kernel_run_fn)(void*                            ctx,
	                             size_t                           batch_size,
	                             const struct kernel_tensor_info* inputs,
	                             size_t                           n_in,
	                             const struct kernel_tensor_info* outputs,
	                             size_t                           n_out);

	typedef void (*kernel_release_fn)(void* ctx);

	/** One compiled-in kernel, as registered by REGISTER_KERNEL. */
/** Flags a kernel registers with (kernel_entry::flags). */
#define KERNEL_FLAG_NONE 0u
/**
 * The kernel reads inputs held in XRT_BO memory in place, streaming them
 * itself, so the runtime does not copy them into cached staging memory first.
 */
#define KERNEL_FLAG_XRT_INPUTS_IN_PLACE (1u << 0)
/**
 * The kernel writes the whole batch directly into the output tensors, so the
 * runtime does not stage outputs and copy them back after the run.
 */
#define KERNEL_FLAG_OUTPUTS_IN_PLACE (1u << 1)
/**
 * The kernel takes a batch whose images are separate buffers in one call,
 * through kernel_tensor_info::images. Without it such a batch is run one image
 * per call when the inputs are read in place, which leaves the kernel no way
 * to spread the images over its threads together.
 */
#define KERNEL_FLAG_IMAGES_APART (1u << 2)

	struct kernel_entry
	{
		const char*          name; /**< matches the "kernel" field of neon_kernel.json */
		kernel_init_fn       init;
		kernel_run_fn        run;
		kernel_release_fn    release;
		unsigned             flags; /**< KERNEL_FLAG_* */
		struct kernel_entry* next;  /**< registry link, set by kernel_register */
	};

	/**
	 * Add a kernel to the registry. Called by REGISTER_KERNEL while the library
	 * loads, before anything can look the registry up; must not log, utils may
	 * not be initialized yet.
	 */
	void kernel_register(struct kernel_entry* entry);

/**
 * Register a kernel with the library. Place once at file scope in the kernel's
 * C file, followed by a semicolon. kname is the bare kernel name: it is the
 * string a sidecar asks for and makes the generated symbols unique. The entry
 * points are type-checked against kernel_init_fn / kernel_run_fn /
 * kernel_release_fn; kflags is a combination of KERNEL_FLAG_* (or
 * KERNEL_FLAG_NONE).
 *
 * The constructor runs when libkernel_runner.so is loaded. Kernel objects are
 * linked into the library directly (not through a static archive), so no
 * --whole-archive is needed to keep them.
 */
#define REGISTER_KERNEL(kname, init_fn, run_fn, release_fn, kflags)                                          \
	static struct kernel_entry kernel_entry_##kname = {                                                      \
		#kname, (init_fn), (run_fn), (release_fn), (kflags), 0                                               \
	};                                                                                                       \
	__attribute__((constructor)) static void kernel_register_##kname(void)                                   \
	{                                                                                                        \
		kernel_register(&kernel_entry_##kname);                                                              \
	}                                                                                                        \
	typedef int kernel_registered_##kname /* swallows the trailing semicolon */

#ifdef __cplusplus
}
#endif
