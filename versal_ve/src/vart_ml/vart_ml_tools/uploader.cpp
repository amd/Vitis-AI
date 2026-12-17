/**
 * @file uploader.cpp
 *
 * @copyright Copyright 2024 Advanced Micro Devices Inc.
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

#include <algorithm>
#include <fstream>
#include <memory>

#include "uploader.h"
#include "io/io.h"
#include "utils/log.h"
#include "utils/shell.h"

namespace
{
struct alignas(64) DdrFileBuffer
{
	static constexpr uint32_t capacity = 4 * 1024 * 1024;
	uint8_t                   bytes[capacity];

	static uint32_t chunk_size(uint64_t remaining)
	{
		// Leave a full line with a short final tail for backends that handle
		// sub-line transfers differently from larger transfers.
		if (remaining > capacity && remaining - capacity < 64)
			return capacity - 64;
		return std::min<uint64_t>(remaining, capacity);
	}
};
} // namespace

int ddr_upload(int argc, const char** argv)
{
	if (argc != 3)
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE, "Usage: vart_ml_tools %s <binary file> <address>.\n", argv[0]);

	std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
	if (!file)
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Could not open DDR input file '%s'.\n", argv[1]);
	const std::streamoff file_size = file.tellg();
	if (file_size < 0 || !file.seekg(0))
		return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_READ_FAILURE,
		                           "Could not determine size of DDR input file '%s'.\n",
		                           argv[1]);

	const uint64_t size = static_cast<uint64_t>(file_size);
	int            err  = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;
	if (size == 0)
		return vart_ml_error::SUCCESS;

	const uint64_t physical_address = parse_uint(argv[2]);
	uint8_t        index;
	if (npu_get_ddr_idx_from_phy_addr(physical_address, &index) != vart_ml_error::SUCCESS)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "DDR address 0x%llx is outside external memory.\n",
		                           static_cast<unsigned long long>(physical_address));

	const uint64_t length = npu_get_extmemlen(index);
	const uint64_t offset = physical_address - npu_get_extmemBaseAddr(index);
	if (offset >= length || size > length - offset || size - 1 > UINT64_MAX - physical_address)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "DDR transfer of %llu bytes at 0x%llx exceeds the memory region.\n",
		                           static_cast<unsigned long long>(size),
		                           static_cast<unsigned long long>(physical_address));

	if (npu_is_xrt_en() && !npu_malloc(length, index))
		return vart_ml_log_err(vart_ml_error::SYSTEM_ERROR_MEM_ALLOC_FAILURE);

	const struct addr address = npu_get_addr_from_phy_addr(physical_address);
	if (npu_is_embedded() && !address.ddr_vaddr)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "Could not map DDR address 0x%llx.\n",
		                           static_cast<unsigned long long>(physical_address));

	auto buffer = std::make_unique<DdrFileBuffer>();
	for (uint64_t offset = 0; offset < size;)
	{
		const uint32_t count = DdrFileBuffer::chunk_size(size - offset);
		if (!file.read(reinterpret_cast<char*>(buffer->bytes), count))
			return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_READ_FAILURE,
			                           "Could not read DDR input file '%s' at byte %llu.\n",
			                           argv[1],
			                           static_cast<unsigned long long>(offset));

		// Some backends round up the last write to a full line.
		const uint32_t padded_count = (count + 63u) / 64 * 64;
		std::fill(buffer->bytes + count, buffer->bytes + padded_count, 0);

		struct addr chunk = address;
		chunk.phy_addr += offset;
		chunk.offset += offset;
		err = npu_write_ddr(chunk, buffer->bytes, count);
		if (err)
			return err;
		offset += count;
	}
	return vart_ml_error::SUCCESS;
}
