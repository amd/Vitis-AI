/**
 * @file ddr_poke.cpp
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
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>

#include "ddr_poke.h"
#include "io/io.h"
#include "utils/fpga_info.h"
#include "utils/log.h"
#include "utils/parsing_combinators.h"
#include "utils/shell.h"

#define BUFFER_BYTE_SIZE 64

int ddr_poke(int argc, const char** argv)
{
	uint32_t buf;

	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	if (npu_is_xrt_en())
		for (size_t i = 0; i < npu_get_nbddrs(); i++)
			npu_malloc(npu_get_extmemlen(i), i);

	switch (argc)
	{
	case 2:
		err = npu_read_ddr(npu_get_addr_from_phy_addr(parse_uint(argv[1])), (uint8_t*)&buf, sizeof(buf));
		if (err)
			return err;

		vart_ml_log(LOG_INFO, "0x%08x\n", buf);
		break;
	case 3:
		buf = parse_uint(argv[2]);
		err = npu_write_ddr(npu_get_addr_from_phy_addr(parse_uint(argv[1])), (uint8_t*)&buf, sizeof(buf));
		if (err)
			return err;

		break;
	default:
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE, "Usage: vart_ml_tools %s <addr> [<value to write>].\n", argv[0]);
	}

	return vart_ml_error::SUCCESS;
}

// CLI indices are relative to their memory type. The IO API takes a combined 8-bit index.
static int parse_memory_index(const char* text, size_t first, size_t limit, uint8_t& index)
{
	char* end;
	text += std::strspn(text, " \t\r\n\f\v");
	const uint64_t value = parse_uint_c(text, &end, 0);
	if (*text == '-' || end == text || *end != '\0')
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE, "Invalid memory index '%s'.\n", text);

	limit = std::min<size_t>(limit, UINT8_MAX + 1u);
	if (first >= limit || value >= limit - first)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DEV_ACCESS_FAILURE,
		                           "Memory index '%s' is out of range (%zu available).\n",
		                           text,
		                           first < limit ? limit - first : 0);
	index = static_cast<uint8_t>(first + value);
	return vart_ml_error::SUCCESS;
}

int ddr_index_poke(int argc, const char** argv)
{
	if (argc != 3 && argc != 4)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "Usage: vart_ml_tools %s <index> <offset> [<value to write>].\n",
		                           argv[0]);

	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	uint8_t index;
	err = parse_memory_index(argv[1], 0, npu_get_nbddrs(), index);
	if (err)
		return err;

	if (npu_is_xrt_en())
		npu_malloc(npu_get_extmemlen(index), index);

	struct addr addr = npu_get_addr_from_idx_and_offset(index, parse_uint(argv[2]));
	uint32_t    buf;
	if (argc == 4)
	{
		buf = parse_uint(argv[3]);
		return npu_write_ddr(addr, (uint8_t*)&buf, sizeof(buf));
	}
	err = npu_read_ddr(addr, (uint8_t*)&buf, sizeof(buf));
	if (!err)
		vart_ml_log(LOG_INFO, "0x%08x\n", buf);
	return err;
}

static int check_memtile_support(void)
{
	if (npu_is_xrt_en())
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNSUPPORTED_FEATURE,
		                           "Memtiles are not accessible using XRT.\n");

	if (npu_is_devmem_en())
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNSUPPORTED_FEATURE,
		                           "Memtiles are not accessible using DEVMEM.\n");

	enum FpgaArchitecture arch;
	int                   err = npu_get_architecture(&arch);
	if (err)
		return err;

	if (arch != AIEML_V1C && arch != AIEML_V2A)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNSUPPORTED_FEATURE,
		                           "Memtiles are only supported on AIEML_V1C and AIEML_V2A architecture.\n");

	return vart_ml_error::SUCCESS;
}

int memtile_poke(int argc, const char** argv)
{
	uint32_t buf;

	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	err = check_memtile_support();
	if (err)
		return err;

	switch (argc)
	{
	case 2:
		err = npu_read_ddr(npu_get_addr_from_phy_addr(parse_uint(argv[1])), (uint8_t*)&buf, sizeof(buf));
		if (err)
			return err;

		vart_ml_log(LOG_INFO, "0x%08x\n", buf);
		break;
	case 3:
		buf = parse_uint(argv[2]);
		err = npu_write_ddr(npu_get_addr_from_phy_addr(parse_uint(argv[1])), (uint8_t*)&buf, sizeof(buf));
		if (err)
			return err;

		break;
	default:
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE, "Usage: vart_ml_tools %s <addr> [<value to write>].\n", argv[0]);
	}

	return vart_ml_error::SUCCESS;
}

int memtile_index_poke(int argc, const char** argv)
{
	if (argc != 3 && argc != 4)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "Usage: vart_ml_tools %s <index> <offset> [<value to write>].\n",
		                           argv[0]);

	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	err = check_memtile_support();
	if (err)
		return err;

	uint8_t index;
	err = parse_memory_index(argv[1], npu_get_nbddrs(), npu_get_nbextmems(), index);
	if (err)
		return err;

	struct addr addr = npu_get_addr_from_idx_and_offset(index, parse_uint(argv[2]));
	uint32_t    buf;
	if (argc == 4)
	{
		buf = parse_uint(argv[3]);
		return npu_write_ddr(addr, (uint8_t*)&buf, sizeof(buf));
	}
	err = npu_read_ddr(addr, (uint8_t*)&buf, sizeof(buf));
	if (!err)
		vart_ml_log(LOG_INFO, "0x%08x\n", buf);
	return err;
}

static uint32_t load_ddr_word(const uint8_t* bytes, size_t count)
{
	uint32_t word = 0;
	std::memcpy(&word, bytes, count);
	if constexpr (std::endian::native == std::endian::big)
		word >>= (sizeof(word) - count) * 8;
	return word;
}

int ddr_index_poke_range(int argc, const char** argv)
{
	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	if (argc != 4 && argc != 5)
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE,
		    "Usage: vart_ml_tools %s <index> <offset> <size> [<32-bit pattern to write>].\n",
		    argv[0]);

	uint8_t index;
	err = parse_memory_index(argv[1], 0, npu_get_nbddrs(), index);
	if (err)
		return err;

	if (npu_is_xrt_en())
		npu_malloc(npu_get_extmemlen(index), index);

	struct addr addr = npu_get_addr_from_idx_and_offset(index, parse_uint(argv[2]));
	uint64_t    size = parse_uint(argv[3]);

	alignas(64) std::array<uint32_t, BUFFER_BYTE_SIZE / sizeof(uint32_t)> words;
	auto*      bytes   = reinterpret_cast<uint8_t*>(words.data());
	const bool writing = argc == 5;
	if (writing)
		words.fill(parse_uint(argv[4]));

	while (size != 0)
	{
		const uint32_t count = std::min<uint64_t>(size, BUFFER_BYTE_SIZE);
		err                  = writing ? npu_write_ddr(addr, bytes, count) : npu_read_ddr(addr, bytes, count);
		if (err)
			return err;

		if (!writing)
		{
			std::cout << std::hex << std::setfill('0');
			const size_t full_words = count / sizeof(uint32_t);
			for (size_t i = 0; i < full_words; ++i)
				std::cout << "0x" << std::setw(8) << words[i] << '\n';

			const unsigned tail_bytes = count % sizeof(uint32_t);
			if (tail_bytes != 0)
				std::cout << "0x" << std::setw(2 * tail_bytes)
				          << load_ddr_word(bytes + full_words * sizeof(uint32_t), tail_bytes) << '\n';
		}

		addr.offset += count;
		addr.phy_addr += count;
		size -= count;
	}
	return vart_ml_error::SUCCESS;
}

int ddr_index_compare_range(int argc, const char** argv)
{
	int err = npu_connect_peripherals();
	if (err)
		return err;

	err = npu_connect_ip(0);
	if (err)
		return err;

	if (argc != 5)
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE,
		    "Usage: vart_ml_tools %s <index> <offset> <size> <32-bit pattern to compare to>.\n",
		    argv[0]);

	uint8_t index;
	err = parse_memory_index(argv[1], 0, npu_get_nbddrs(), index);
	if (err)
		return err;

	if (npu_is_xrt_en())
		npu_malloc(npu_get_extmemlen(index), index);

	struct addr    addr    = npu_get_addr_from_idx_and_offset(index, parse_uint(argv[2]));
	uint64_t       size    = parse_uint(argv[3]);
	const uint32_t pattern = parse_uint(argv[4]);

	alignas(64) uint8_t bytes[BUFFER_BYTE_SIZE];
	while (size != 0)
	{
		const uint32_t count = std::min<uint64_t>(size, BUFFER_BYTE_SIZE);
		err                  = npu_read_ddr(addr, bytes, count);
		if (err)
			return err;

		for (size_t i = 0; i < count; i += sizeof(pattern))
		{
			const size_t word_bytes = std::min(sizeof(pattern), count - i);
			if (std::memcmp(bytes + i, &pattern, word_bytes) != 0)
				std::cout << std::hex << "0x" << std::setfill('0') << std::setw(8) << addr.phy_addr + i
				          << "\t0x" << std::setw(2 * word_bytes) << load_ddr_word(bytes + i, word_bytes)
				          << '\n';
		}

		addr.offset += count;
		addr.phy_addr += count;
		size -= count;
	}

	return vart_ml_error::SUCCESS;
}
