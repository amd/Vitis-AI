/**
 * @file run_snapshot_bin.cpp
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

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <sys/stat.h>
#include <vector>

#include "io/io.h"
#include "npu_runner.h"
#include "utils/log.h"
#include "utils/npu_reg.h"

struct srv_access
{
	uint8_t  type;
	uint8_t  mode;
	uint8_t  board_index;
	uint8_t  bar_index;
	uint8_t  reg_index;
	uint64_t reg_offset;
} __attribute__((packed));

// Buffer size for bulk DDR writes. Arbitrary choice balancing memory usage vs call overhead.
static constexpr size_t CHUNK_SIZE           = 4 * 1024 * 1024;
static constexpr size_t DDR_ACCESS_ALIGNMENT = 64;

#define LOADING_BAR_INC 2

static void display_percentage(size_t percent)
{
	if (percent > 100)
		percent = 100;

	std::ostringstream loading_bar;

	loading_bar << "[";

	for (size_t i = 1; i <= percent / LOADING_BAR_INC; i++)
		loading_bar << "=";

	for (size_t i = percent / LOADING_BAR_INC + 1; i <= 100 / LOADING_BAR_INC; i++)
		loading_bar << " ";

	loading_bar << "]\r";

	std::ostringstream display_percent;
	display_percent << std::setw(4) << percent << "% ";

	std::string str_bar = loading_bar.str();
	str_bar.insert(50 / LOADING_BAR_INC + 1, display_percent.str());

	vart_ml_log(LOG_INFO, "\r%s", str_bar.c_str());
	fflush(stdout);
}

static int load_srv_file(npu_snapshot_t* snap, const std::string& srv_path)
{
	std::ifstream srv(srv_path, std::ios::in | std::ios::binary);
	if (!srv.is_open())
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Failed opening SRV file %s.\n", srv_path.c_str());

	FpgaArchitecture arch;
	int              err = npu_get_architecture(&arch);
	if (err)
		return err;

	struct srv_access access;
	size_t            entry_index = 0;
	uint32_t          data;
	while (true)
	{
		srv.read(reinterpret_cast<char*>(&access), sizeof(access));
		if (srv.eof() && !srv.bad() && srv.gcount() == 0)
			break;
		if (!srv || srv.gcount() != sizeof(access))
			return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_READ_FAILURE,
			                           "Failed reading SRV header in %s at entry %zu.\n",
			                           srv_path.c_str(),
			                           entry_index);

		srv.read(reinterpret_cast<char*>(&data), sizeof(data));
		if (!srv || srv.gcount() != sizeof(data))
			return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_READ_FAILURE,
			                           "Failed reading SRV data in %s at entry %zu.\n",
			                           srv_path.c_str(),
			                           entry_index);

		if (access.board_index == 0 && access.bar_index == 0 && access.mode == 1
		    && (is_core_config_addr(access.reg_offset, arch)
		        || is_supervisor_config_addr(access.reg_offset, arch)))
			snap->srv_write_sequence[access.reg_offset] = data;
		entry_index++;
	}

	return vart_ml_error::SUCCESS;
}

static int load_ddr_file(npu_snapshot_t*    snap,
                         uint8_t            ddr_idx,
                         const std::string& ddr_path,
                         size_t             progress_base,
                         size_t             progress_range)
{
	struct stat st;
	if (stat(ddr_path.c_str(), &st) != 0)
	{
		if (errno == ENOENT && snap->config_size[ddr_idx] == 0)
			return vart_ml_error::SUCCESS;
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Failed accessing DDR bin file %s.\n", ddr_path.c_str());
	}
	if (!S_ISREG(st.st_mode) || st.st_size < 0)
		return vart_ml_log_err_msg(
		    vart_ml_error::CONFIG_SNAPSHOT_MALFORMED, "Invalid DDR bin file %s.\n", ddr_path.c_str());

	std::ifstream ddr_file(ddr_path, std::ios::in | std::ios::binary);
	if (!ddr_file.is_open())
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Failed opening DDR bin file %s.\n", ddr_path.c_str());

	// The producer writes full DDR lines, including padding in the final line.
	size_t expected_size = snap->config_size[ddr_idx];
	if (expected_size > std::numeric_limits<size_t>::max() - (DDR_ACCESS_ALIGNMENT - 1))
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_SNAPSHOT_MALFORMED,
		                           "DDR configuration size is too large for %s.\n",
		                           ddr_path.c_str());
	expected_size = (expected_size + DDR_ACCESS_ALIGNMENT - 1) / DDR_ACCESS_ALIGNMENT * DDR_ACCESS_ALIGNMENT;

	size_t data_size = st.st_size;
	if (data_size != expected_size)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_SNAPSHOT_MALFORMED,
		                           "DDR bin file %s size mismatch: expected %zu bytes, got %zu.\n",
		                           ddr_path.c_str(),
		                           expected_size,
		                           data_size);

	struct addr base_addr = snap->config_addr[ddr_idx];

	std::vector<uint8_t> buf(CHUNK_SIZE);
	size_t               offset = 0;
	int                  err;

	vart_ml_log(LOG_DBG, "[VART] Loading DDR %d from %s (%zu bytes)\n", ddr_idx, ddr_path.c_str(), data_size);

	while (offset < data_size)
	{
		size_t to_read = std::min(CHUNK_SIZE, data_size - offset);
		ddr_file.read(reinterpret_cast<char*>(buf.data()), to_read);
		if (!ddr_file || ddr_file.gcount() != static_cast<std::streamsize>(to_read))
			return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_READ_FAILURE,
			                           "Failed reading DDR bin file %s at offset %zu: "
			                           "expected %zu bytes, got %zu.\n",
			                           ddr_path.c_str(),
			                           offset,
			                           to_read,
			                           static_cast<size_t>(ddr_file.gcount()));

		size_t actually_read = ddr_file.gcount();

		struct addr chunk_addr = base_addr;
		chunk_addr.phy_addr += offset;
		chunk_addr.offset += offset;

		if (snap->checkConfig)
		{
			std::vector<uint8_t> readback(actually_read);
			err = npu_read_ddr(chunk_addr, readback.data(), actually_read);
			if (err)
				return err;
			if (memcmp(readback.data(), buf.data(), actually_read) != 0)
				return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
				                           "DDR %d mismatch at offset 0x%llx.\n",
				                           ddr_idx,
				                           (unsigned long long)offset);
		}
		else
		{
			err = npu_write_ddr(chunk_addr, buf.data(), actually_read);
			if (err)
				return err;
		}

		offset += actually_read;

		display_percentage(progress_base + (offset * progress_range) / data_size);
	}

	return vart_ml_error::SUCCESS;
}

int npu_run_snapshot_bin(npu_snapshot_t* snap)
{
	int err;

	uint8_t nb_ddrs     = npu_get_nb_ddrs();
	size_t  slice_range = 100 / nb_ddrs;

	if (!snap->checkConfig)
	{
		std::string srv_path = snap->path + "/snapshot.dump.srv.bin";
		err                  = load_srv_file(snap, srv_path);
		if (err)
			return err;
	}

	display_percentage(0);

	for (uint8_t i = 0; i < nb_ddrs; i++)
	{
		std::string ddr_path = snap->path + "/snapshot.dump.ddr" + std::to_string(i) + ".bin";
		err                  = load_ddr_file(snap, i, ddr_path, i * slice_range, slice_range);
		if (err)
			return err;
		display_percentage((i + 1) * slice_range);
	}

	display_percentage(100);
	if (snap->checkConfig)
		vart_ml_log(LOG_INFO, "\n[VART] config is correct in DDR\n");
	else
		vart_ml_log(LOG_INFO, "\n");

	return vart_ml_error::SUCCESS;
}
