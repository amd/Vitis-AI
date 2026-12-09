/**
 * @file downloader.cpp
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
#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>

#include "downloader.h"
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

int ddr_download(int argc, const char** argv)
{
	if (argc != 4)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "Usage: vart_ml_tools %s <addr> <size> <binary file>.\n",
		                           argv[0]);

	const char* size_arg = argv[2] + std::strspn(argv[2], " \t\r\n\f\v");
	char*       end;
	errno               = 0;
	const uint64_t size = parse_uint_c(size_arg, &end, 0);
	if (errno == ERANGE || *size_arg == '-' || end == size_arg || *end != '\0')
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE, "Invalid download size '%s'.\n", argv[2]);

	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	struct addr address{};
	if (size != 0)
	{
		const uint64_t physical_address = parse_uint(argv[1]);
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

		address = npu_get_addr_from_phy_addr(physical_address);
		if (npu_is_embedded() && !address.ddr_vaddr)
			return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
			                           "Could not map DDR address 0x%llx.\n",
			                           static_cast<unsigned long long>(physical_address));
	}

	std::ofstream outfile(argv[3], std::ios::binary);
	if (!outfile)
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Could not open DDR output file '%s'.\n", argv[3]);

	if (size != 0)
	{
		auto buffer = std::make_unique<DdrFileBuffer>();
		for (uint64_t offset = 0; offset < size;)
		{
			const uint32_t count = DdrFileBuffer::chunk_size(size - offset);
			struct addr    chunk = address;
			chunk.phy_addr += offset;
			chunk.offset += offset;
			err = npu_read_ddr(chunk, buffer->bytes, count);
			if (err)
				return err;
			if (!outfile.write(reinterpret_cast<const char*>(buffer->bytes), count))
				return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_OPERATION_FAILURE,
				                           "Could not write DDR output file '%s' at byte %llu.\n",
				                           argv[3],
				                           static_cast<unsigned long long>(offset));
			offset += count;
		}
	}
	outfile.close();
	if (!outfile)
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_CLOSE_FAILURE, "Could not close DDR output file '%s'.\n", argv[3]);
	return vart_ml_error::SUCCESS;
}
