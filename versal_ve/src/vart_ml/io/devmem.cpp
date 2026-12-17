/**
 * @file embedded_api_implem_devmem.cpp
 *
 * @copyright Copyright 2025 Advanced Micro Devices Inc.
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
#include <assert.h>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "devmem.h"
#include "utils/fpga_info.h"
#include "utils/log.h"
#include "utils/npu_reg.h"
#include "utils/shell.h"

#define DEFAULT_IP_NAME "npu"
#define FAMILYPATH      "/proc/device-tree/model"

#define STRINGTOUL(x) (parse_uint(x))

static FpgaFamily       l_family;
static FpgaArchitecture l_arch;

static std::mutex devmem_mutex;
static int        npufd;
static bool       is_peripheral_ready = false;
static bool       is_arch_set         = false;

/* M_AXI_HPM0_FPD is 128-bit, but CTRLBus is 32-bit. Supporting accesses not
   aligned to 128 bits would be too costly, so we simply drop the two least
   significant bits of the offset. Therefore, CTRLBus offsets have to be
   multiplied by 4, which is done implicitly by pointer arithmetic when
   indexing ctrlbus_base since it is an uint32_t*.
*/

typedef struct
{
	volatile void* base_vaddr = nullptr;
	size_t         phy_addr;
	size_t         size;
} mem_desc;

typedef struct
{
	uint32_t                           timestamp;
	std::string                        kernel_name;
	mem_desc                           ctrlbus;
	std::map<std::string, std::string> fpga_info;
	int32_t                            connect_count;
} ip_handle;

typedef struct
{
	size_t   ddr_idx;
	uint64_t offset;
	uint64_t allocation_offset;
	size_t   references = 1;
} ddr_coordinates;

typedef struct
{
	uint64_t pid;
	uint64_t phy_addr;
	uint64_t size = 0;
	uint64_t requested_size;
	// Parent reservations count the allocation and every live view.
	size_t allocation_references = 0;
} ddr_block;

typedef struct
{
	mem_desc                         noc;
	std::vector<mem_desc>            ddr;
	std::vector<ip_handle>           ip;
	std::map<void*, ddr_coordinates> local_ddr_map;
	std::map<uint64_t, ddr_block>    ddr_map[MAXDDRS];
} DEVMEMHandle;

static std::uint32_t get_cell(const std::vector<std::uint8_t>& reg, size_t byte_offset)
{
	if (byte_offset + 4 > reg.size())
		throw std::runtime_error("Out of range access to device node reg attribute");
	return (std::uint32_t(reg[byte_offset + 0]) << 24) | (std::uint32_t(reg[byte_offset + 1]) << 16)
	       | (std::uint32_t(reg[byte_offset + 2]) << 8) | (std::uint32_t(reg[byte_offset + 3]) << 0);
}

static int get_devicetree_node_reg_cells(std::string path, std::uint64_t& addr, std::uint64_t& size)
{
	std::ifstream file(path + "/reg", std::ios::binary);
	if (!file)
		return vart_ml_log_err_msg(FILE_ACCESS_OPEN_FAILURE, "Failed to open %s/reg.\n", path.c_str());

	std::vector<std::uint8_t> reg_buffer((std::istreambuf_iterator<char>(file)),
	                                     std::istreambuf_iterator<char>());
	file.close();

	if (reg_buffer.size() != 16)
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE,
		                           "Unexpected reg size in %s/reg: %zu bytes.\n",
		                           path.c_str(),
		                           reg_buffer.size());

	// Interpret as 2 address cells + 2 size cells (common on ARM64 buses)
	addr = (std::uint64_t(get_cell(reg_buffer, 0)) << 32) | get_cell(reg_buffer, 4);
	size = (std::uint64_t(get_cell(reg_buffer, 8)) << 32) | get_cell(reg_buffer, 12);

	return vart_ml_error::SUCCESS;
}

static bool starts_with(const std::string& s, const std::string& prefix)
{
	return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

static bool ends_with(const std::string& s, const std::string& suffix)
{
	return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static int get_devicetree_fpgafamily(FpgaFamily* family)
{
	*family = ZYNQ;

	FILE* f;
	if ((f = fopen(FAMILYPATH, "r")) == NULL)
		return vart_ml_log_err_msg(FILE_ACCESS_OPEN_FAILURE, "Failed to open " FAMILYPATH ".\n");

	char s[64];
	if (fgets(s, sizeof(s), f) == NULL)
	{
		fclose(f);
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE,
		                           "Failed to retrieve fpga family from device tree.\n");
	}
	fclose(f);

	for (size_t i = 0; i < strlen(s); i++)
	{
		if (strncmp(s + i, "Versal", sizeof("Versal") - 1) == 0)
		{
			*family = VERSAL;
			return SUCCESS;
		}
		else if (strncmp(s + i, "ZynqMP", sizeof("ZynqMP") - 1) == 0)
		{
			*family = ZYNQ;
			return SUCCESS;
		}
	}

	return vart_ml_log_err_msg(CONFIG_UNEXPECTED_FPGA_FAMILY, "Unknown FPGA family.\n");
}

static int get_devicetree_npu_dev_node_attributes(DEVMEMHandle* devmem_handle)
{
	std::string devpath    = "/proc/device-tree";
	std::string symbolpath = "/proc/device-tree/__symbols__";

	/* key = filename, value = path */
	/* Note: using a map ensures scanning in key's alphabetic order */
	std::map<std::string, std::string> dev_nodes;

	/* Look for NPU IPs and noc */
	std::string prefix(DEFAULT_IP_NAME);
	if (l_family == VERSAL)
		prefix += "_versal";
	else
		prefix += "_zynqmp";

	std::error_code                           fs_error;
	const std::filesystem::directory_iterator symbols(symbolpath, fs_error);
	if (fs_error)
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE, "Cannot read %s.\n", symbolpath.c_str());

	for (const auto& entry : symbols)
		if (starts_with(entry.path().filename().string(), prefix))
		{
			const auto filename  = entry.path().filename().string();
			const auto separator = filename.rfind('_');

			/*
			 * Check that the suffix following the underscore is non-empty and
			 * it is either an IP id or "noc"
			 */
			if ((separator != std::string::npos) && (separator + 1 < filename.size()))
			{
				const std::string_view suffix{ filename.data() + separator + 1,
					                           filename.size() - (separator + 1) };

				/* Check if suffix is all digits */
				bool is_num = true;
				for (unsigned char ch : suffix)
					if (ch < '0' || ch > '9')
					{
						is_num = false;
						break;
					}

				/* If suffix is not numerical nor "noc", skip */
				if (!is_num && suffix != "noc")
					continue;

				/* Extract referenced file from symbol */
				std::ifstream file(entry.path());
				std::string   line;
				if (!std::getline(file, line) || line.empty() || line.front() != '/')
					return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE,
					                           "Invalid device tree symbol %s.\n",
					                           filename.c_str());

				/* Remove trailing null terminator character */
				if (line.back() == '\0')
					line.pop_back();

				dev_nodes[filename] = devpath + line;
			}
		}

	/* Open file and extract dev node address and size */
	for (const auto& [filename, path] : dev_nodes)
	{
		if (ends_with(filename, "_noc"))
		{
			int err =
			    get_devicetree_node_reg_cells(path, devmem_handle->noc.phy_addr, devmem_handle->noc.size);
			if (err)
				return err;
		}
		else
		{
			ip_handle ip{};
			ip.kernel_name = filename;
			int err        = get_devicetree_node_reg_cells(path, ip.ctrlbus.phy_addr, ip.ctrlbus.size);
			if (err)
				return err;

			devmem_handle->ip.push_back(std::move(ip));
		}
	}

	return vart_ml_error::SUCCESS;
}

static int get_devicetree_ddr_attributes(DEVMEMHandle* devmem_handle)
{
	/*
	 * Access reserved memory nodes for VART ML in all N DDRs(nbddrs) from below locations on filesystem
	 *
	 * Below entries for VEK280 where there are 3 DDRs
	 * /proc/device-tree/reserved-memory/ddr0-npu_<family>@0/reg
	 * /proc/device-tree/reserved-memory/ddr1-npu_<family>@0/reg
	 * /proc/device-tree/reserved-memory/ddr2-npu_<family>@0/reg
	 *
	 */

	/* Look for DDR */
	std::filesystem::path ddrpath = "/proc/device-tree/reserved-memory";
	std::string           prefix  = "ddr";
	std::string           suffix  = "-npu_";

	std::vector<std::string> ddr_nodes;

	if (l_family == VERSAL)
		suffix += "versal@0";
	else
		suffix += "zynqmp@0";

	/* Look for DDR nodes in device tree */
	std::error_code                           fs_error;
	const std::filesystem::directory_iterator reserved_memory(ddrpath, fs_error);
	if (fs_error)
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE, "Cannot read %s.\n", ddrpath.c_str());

	for (const auto& entry : reserved_memory)
	{
		const std::string filename = entry.path().filename().string();

		/* DDR node found, extract ddr attributes */
		if (starts_with(filename, prefix) && ends_with(filename, suffix))
			ddr_nodes.push_back(entry.path().string());
	}

	if (ddr_nodes.empty())
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_BAD_DDR_INDEX,
		                           "No DDR node found in device tree.\n");
	if (ddr_nodes.size() > MAXDDRS)
		return vart_ml_log_err_msg(DEVICE_BAD_DDR_INDEX, "Too many DDR nodes (%zu).\n", ddr_nodes.size());

	// Filesystem iteration order is unspecified; preserve the numeric DDR order.
	std::sort(ddr_nodes.begin(), ddr_nodes.end(), [&](const std::string& lhs, const std::string& rhs) {
		const auto lhs_name = std::filesystem::path(lhs).filename().string();
		const auto rhs_name = std::filesystem::path(rhs).filename().string();
		return parse_uint(lhs_name.substr(prefix.size()), 10)
		       < parse_uint(rhs_name.substr(prefix.size()), 10);
	});

	/* Read ddr attributes from reg file */
	for (auto& path : ddr_nodes)
	{
		mem_desc ddr_desc;

		int err = get_devicetree_node_reg_cells(path, ddr_desc.phy_addr, ddr_desc.size);
		if (err)
			return err;

		devmem_handle->ddr.push_back(std::move(ddr_desc));
	}

	return vart_ml_error::SUCCESS;
}

int create_ip_context(void** handle)
{
	auto devmem_handle = std::make_unique<DEVMEMHandle>();

	vart_ml_log(LOG_WARN,
	            "Warning: when using PS DDR for VART ML, using /dev/mem will result in memory corruption "
	            "unless the area VART ML uses is reserved with a reserved-memory device tree node or with "
	            "the mem/memmap kernel parameters.\n");

	int err = get_devicetree_fpgafamily(&l_family);
	if (err)
		return err;

	err = get_devicetree_npu_dev_node_attributes(devmem_handle.get());
	if (err)
		return err;

	err = get_devicetree_ddr_attributes(devmem_handle.get());
	if (err)
		return err;

	if ((npufd = open("/dev/mem", O_RDWR, O_SYNC)) == -1)
		return vart_ml_log_err_msg(FILE_ACCESS_OPEN_FAILURE, "Failed to open /dev/mem.\n");

	for (auto& ip : devmem_handle->ip)
	{
		void* base =
		    mmap(NULL, ip.ctrlbus.size, PROT_READ | PROT_WRITE, MAP_SHARED, npufd, ip.ctrlbus.phy_addr);
		if (base == MAP_FAILED)
		{
			err = vart_ml_log_err_msg(SYSTEM_ERROR_MMAP_FAILURE, "Failed to mmap ctrlbus.\n");
			destroy_ip_context(devmem_handle.release());
			return err;
		}

		ip.ctrlbus.base_vaddr = base;
		ip.timestamp          = static_cast<uint32_t*>(base)[0];
	}

	*handle = devmem_handle.release();

	return vart_ml_error::SUCCESS;
}

static int disconnect_ip_helper(ip_handle& ip)
{
	if (ip.ctrlbus.base_vaddr && munmap((void*)ip.ctrlbus.base_vaddr, ip.ctrlbus.size))
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap CtrlBus.\n");

	return vart_ml_error::SUCCESS;
}

int disconnect_ip(void* handle, uint32_t ip_idx)
{
	std::lock_guard<std::mutex> disconnect_ip_mutex_lock(devmem_mutex);

	uint32_t nb_ip = get_nb_ip(handle);
	if (ip_idx >= nb_ip)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%u)\n",
		                           ip_idx,
		                           nb_ip);

	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	auto&         ip            = devmem_handle->ip[ip_idx];

	if (ip.connect_count <= 0)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "Unexpected IP connection counter (%d). Disconnect operation failed.\n",
		                           ip.connect_count);

	--ip.connect_count;

	return vart_ml_error::SUCCESS;
}

static int parse_ip_fpga_info(void* handle, uint32_t ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	auto& ip = devmem_handle->ip[ip_idx];

	int err = parse_fpga_info(ip.timestamp, ip.fpga_info);
	if (err)
		return err;

	auto& fpga_info = ip.fpga_info;

	enum FpgaFamily family;
	std::string     family_info = fpga_info["general.family"];

	if (family_info == "VERSAL")
		family = VERSAL;
	else if ((family_info == "ULTRASCALE" || family_info == "USCALE" || family_info == "USCALE_PLUS"))
		family = ZYNQ;
	else
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_FPGA_FAMILY,
		                           "Unknown FPGA family %s (general.family).\n",
		                           family_info.c_str());

	// Check match between device tree and fpga info family.
	if (is_peripheral_ready && (family != l_family))
		return vart_ml_log_err_msg(
		    vart_ml_error::CONFIG_UNEXPECTED_FPGA_FAMILY,
		    "FPGA INFO family %s (general.family) differs from device tree family %s.\n",
		    family_info.c_str(),
		    stringFromFpgaFamily(l_family));

	// Set architecture
	if (!is_arch_set)
	{
		std::string arch_info = fpga_info["general.architecture"];
		if (arch_info != "V1" && arch_info != "V2" && arch_info != "AIEML_V1C")
			return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARCH_FAMILY,
			                           "Unknown FPGA architecture %s (general.architecture).\n",
			                           arch_info.c_str());

		l_arch      = stringToArch(arch_info.c_str());
		is_arch_set = true;
	}

	return vart_ml_error::SUCCESS;
}

// Caller holds devmem_mutex; the control bus is mapped during context creation.
static void
set_ddr_base_address(void* handle, uint32_t ip_idx, const std::vector<mem_desc>& ddr, uint32_t mctrl_ddr_id)
{
	for (size_t i = 0; i < ddr.size(); ++i)
	{
		const uint64_t mem_base = ddr[i].phy_addr;
		const uint32_t low_offset =
		    (l_arch == FpgaArchitecture::V2) ? VERSAL_BASE_MEM_OFFSET_V2(i) : VERSAL_BASE_MEM_OFFSET_V1C(i);
		const uint32_t high_offset = low_offset + sizeof(uint32_t);

		write_register(handle, low_offset, static_cast<uint32_t>(mem_base), ip_idx);
		write_register(handle, high_offset, static_cast<uint32_t>(mem_base >> 32), ip_idx);
	}

	// V2 has no master-control DDR ID register.
	if (l_arch != FpgaArchitecture::AIEML_V1C)
		return;

	write_register(handle, MCTRL_DDR_ID_V1C, mctrl_ddr_id, ip_idx);
}

int connect_ip(void* handle, uint32_t ip_idx)
{
	std::lock_guard<std::mutex> connect_ip_mutex_lock(devmem_mutex);

	const uint32_t nb_ip = get_nb_ip(handle);
	if (ip_idx >= nb_ip)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%u)\n",
		                           ip_idx,
		                           nb_ip);

	auto& ip = ((DEVMEMHandle*)handle)->ip[ip_idx];

	if (ip.fpga_info.empty())
	{
		int err = parse_ip_fpga_info(handle, ip_idx);
		if (err)
			return err;
	}

	if (ip.connect_count == 0 && is_peripheral_ready
	    && (l_arch == FpgaArchitecture::V2 || l_arch == FpgaArchitecture::AIEML_V1C))
	{
		uint32_t mctrl_ddr_id = 0;
		if (l_arch == FpgaArchitecture::AIEML_V1C)
		{
			const int err =
			    get_fpga_info_uint32(ip.fpga_info,
			                         "externalMemoryOrganization.genericMemorySectionId.externalMemory",
			                         mctrl_ddr_id);
			if (err)
				return err;
		}
		set_ddr_base_address(handle, ip_idx, ((DEVMEMHandle*)handle)->ddr, mctrl_ddr_id);
	}

	ip.connect_count++;

	return vart_ml_error::SUCCESS;
}

int connect_peripherals(void* handle)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> connect_peripherals_mutex_lock(devmem_mutex);

	// Mmap DDR and NOC if not yet done.
	if (!is_peripheral_ready)
	{
		if (l_family == VERSAL && devmem_handle->noc.size == 0)
			return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE, "Missing NOC region.\n");

		auto ddr = devmem_handle->ddr;
		int  err = vart_ml_error::SUCCESS;
		for (size_t i = 0; i < ddr.size(); i++)
		{
			auto& region = ddr[i];
			void* base = mmap(NULL, region.size, PROT_READ | PROT_WRITE, MAP_SHARED, npufd, region.phy_addr);
			if (base == MAP_FAILED)
			{
				err = vart_ml_log_err_msg(SYSTEM_ERROR_MMAP_FAILURE, "Failed to mmap DDR %zu.\n", i);
				break;
			}
			region.base_vaddr = base;
		}

		if (!err && l_family == VERSAL)
		{
			auto& noc  = devmem_handle->noc;
			void* base = mmap(NULL, noc.size, PROT_READ | PROT_WRITE, MAP_SHARED, npufd, noc.phy_addr);
			if (base == MAP_FAILED)
				err = vart_ml_log_err_msg(SYSTEM_ERROR_MMAP_FAILURE, "Failed to mmap NOC.\n");
			else
				noc.base_vaddr = base;
		}

		if (err)
		{
			for (const auto& region : ddr)
				if (region.base_vaddr && munmap((void*)region.base_vaddr, region.size))
					vart_ml_log_err_msg(SYSTEM_ERROR_UNMAP_FAILURE, "munmap VART ML DDR.\n");
			return err;
		}

		devmem_handle->ddr  = std::move(ddr);
		is_peripheral_ready = true;
	}

	return vart_ml_error::SUCCESS;
}

int get_ip_from_timestamp(void* handle, uint32_t timestamp, uint32_t* ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	for (size_t i = 0; i < devmem_handle->ip.size(); i++)
		if (timestamp == devmem_handle->ip[i].timestamp)
		{
			*ip_idx = i;
			return vart_ml_error::SUCCESS;
		}

	return vart_ml_log_err_msg(vart_ml_error::CONFIG_TIMESTAMP_MATCH_NOT_FOUND,
	                           "Failed to find an IP which timestamp matches 0x%08x.\n",
	                           timestamp);
}

int get_timestamp_from_ip(void* handle, uint32_t ip_idx, uint32_t* timestamp)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	if (ip_idx >= devmem_handle->ip.size())
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNEXPECTED_ARG_VALUE,
		                           "Requested IP index %u exceeds IP count (%zu).\n",
		                           ip_idx,
		                           devmem_handle->ip.size());

	*timestamp = devmem_handle->ip[ip_idx].timestamp;

	return vart_ml_error::SUCCESS;
}

int get_ip(void* handle, bool is_pp, uint32_t* ip_idx)
{
	if (is_pp)
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNSUPPORTED_FEATURE,
		                           "Failed to find a PP IP in the device list.\n");

	if (get_nb_ip(handle) > 1)
		return vart_ml_log_err_msg(
		    vart_ml_error::DEVICE_UNEXPECTED_ARG_VALUE,
		    "There is more than one NPU IP in the device list. Unable to make selection.\n");

	*ip_idx = 0;
	return vart_ml_error::SUCCESS;
}

uint32_t get_nb_ip(void* handle)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	return devmem_handle->ip.size();
}

uint32_t get_nb_pp(void* handle)
{
	(void)handle;
	return 0;
}

int get_ip_is_pp(void* handle, uint32_t ip_idx, bool* is_pp)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	if (ip_idx >= devmem_handle->ip.size())
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%zu)\n",
		                           ip_idx,
		                           devmem_handle->ip.size());
	*is_pp = false;
	return vart_ml_error::SUCCESS;
}

uint32_t read_register(void* handle, uint32_t offset, uint32_t ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	return ((uint32_t*)(devmem_handle->ip[ip_idx].ctrlbus.base_vaddr))[offset];
}

void write_register(void* handle, uint32_t offset, uint32_t data, uint32_t ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	((uint32_t*)(devmem_handle->ip[ip_idx].ctrlbus.base_vaddr))[offset] = data;
}

static size_t ddr_mapping_remaining(const DEVMEMHandle& handle, const void* ptr)
{
	const auto address = reinterpret_cast<uintptr_t>(ptr);
	for (const auto& region : handle.ddr)
	{
		const auto start = reinterpret_cast<uintptr_t>(region.base_vaddr);
		if (address >= start && address - start < region.size)
			return region.size - (address - start);
	}
	return 0;
}

static bool
valid_ddr_transfer(const DEVMEMHandle* handle, const struct addr& addr, const void* buf, uint32_t size)
{
	if (!handle || !is_peripheral_ready || !addr.ddr_vaddr || !buf)
		return false;

	uint64_t remaining = ddr_mapping_remaining(*handle, addr.ddr_vaddr);
	if (addr.allocation_size != 0)
		remaining = std::min(remaining, addr.allocation_size);
	if (addr.offset > remaining || size > remaining - addr.offset)
		return false;

	// The caller's buffer can itself be in a mapped DDR bank.
	const size_t buf_remaining = ddr_mapping_remaining(*handle, buf);
	return buf_remaining == 0 || size <= buf_remaining;
}

static void copy_ddr_bytes(uint8_t* dst, const uint8_t* src, size_t size)
{
	constexpr size_t        line_size = 64;
	volatile uint8_t*       byte_dst  = dst;
	const volatile uint8_t* byte_src  = src;
	const auto              dst_addr  = reinterpret_cast<uintptr_t>(dst);
	const auto              src_addr  = reinterpret_cast<uintptr_t>(src);

	if (dst_addr > src_addr && dst_addr - src_addr < size)
	{
		// Copy overlapping DDR ranges backwards before overwriting unread bytes.
		for (size_t i = size; i != 0; --i)
			byte_dst[i - 1] = byte_src[i - 1];
		return;
	}

	size_t       copied = 0;
	const size_t offset = dst_addr % line_size;
	if (src_addr % line_size == offset && std::max(dst_addr, src_addr) - std::min(dst_addr, src_addr) >= size)
	{
		// A full-line copy is safe once both endpoints reach a line boundary.
		const size_t head = std::min((line_size - offset) % line_size, size);
		for (; copied < head; ++copied)
			byte_dst[copied] = byte_src[copied];

		const size_t bulk = (size - head) / line_size * line_size;
		if (bulk != 0)
		{
			std::memcpy(dst + head, src + head, bulk);
			copied += bulk;
		}
	}

	// Either endpoint can be mapped DDR. Keep the remaining accesses byte-wide.
	for (; copied < size; ++copied)
		byte_dst[copied] = byte_src[copied];
}

int read_ddr(void* handle, struct addr addr, uint8_t* buf, uint32_t size)
{
	if (size == 0)
		return vart_ml_error::SUCCESS;

	std::lock_guard lock(devmem_mutex);
	if (!valid_ddr_transfer(static_cast<const DEVMEMHandle*>(handle), addr, buf, size))
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "Invalid devmem read: base %p, offset %llu, size %u.\n",
		                           addr.ddr_vaddr,
		                           static_cast<unsigned long long>(addr.offset),
		                           size);

	copy_ddr_bytes(buf, static_cast<const uint8_t*>(addr.ddr_vaddr) + addr.offset, size);
	return vart_ml_error::SUCCESS;
}

int write_ddr(void* handle, struct addr addr, const uint8_t* buf, uint32_t size)
{
	if (size == 0)
		return vart_ml_error::SUCCESS;

	std::lock_guard lock(devmem_mutex);
	if (!valid_ddr_transfer(static_cast<const DEVMEMHandle*>(handle), addr, buf, size))
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "Invalid devmem write: base %p, offset %llu, size %u.\n",
		                           addr.ddr_vaddr,
		                           static_cast<unsigned long long>(addr.offset),
		                           size);

	copy_ddr_bytes(static_cast<uint8_t*>(addr.ddr_vaddr) + addr.offset, buf, size);
	return vart_ml_error::SUCCESS;
}

void read_noc(void* handle, uint64_t offset, uint32_t* buf, uint32_t wordsize)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	uint32_t* src = (uint32_t*)((uint8_t*)devmem_handle->noc.base_vaddr + offset);
	for (size_t i = 0; i < wordsize; i++)
		*buf++ = *src++;
}

void write_noc(void* handle, uint64_t offset, const uint32_t* buf, uint32_t wordsize)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	uint32_t* dest = (uint32_t*)((uint8_t*)devmem_handle->noc.base_vaddr + offset);
	for (size_t i = 0; i < wordsize; i++)
		*dest++ = *buf++;
}

uint64_t get_phy_addr(void* handle, void* ddr_vaddr)
{
	std::lock_guard<std::mutex> lock(devmem_mutex);
	DEVMEMHandle*               devmem_handle = (DEVMEMHandle*)handle;

	std::map<void*, ddr_coordinates>::iterator local_ddr_itr = devmem_handle->local_ddr_map.find(ddr_vaddr);

	if (local_ddr_itr == devmem_handle->local_ddr_map.end())
		return 0;

	size_t   ddr_idx = local_ddr_itr->second.ddr_idx;
	uint64_t offset  = local_ddr_itr->second.offset;

	std::map<uint64_t, ddr_block>::iterator ddr_itr = devmem_handle->ddr_map[ddr_idx].find(offset);

	if (ddr_itr != devmem_handle->ddr_map[ddr_idx].end())
		return ddr_itr->second.phy_addr;

	return 0;
}

void* get_vaddr(void* handle, void* ddr_vaddr)
{
	(void)handle;
	return ddr_vaddr;
}

void* get_base_vaddr(void* handle, size_t ddrIdx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	return (void*)devmem_handle->ddr[ddrIdx].base_vaddr;
}

static uint64_t get_nbuff_conf_val(void* handle, uint64_t phy_addr)
{
	if (!is_arch_set)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	if (l_arch != AIEML_V1C)
	{
		for (size_t i = 0; i < get_nbddrs(handle); i++)
		{
			size_t base = get_extmemBaseAddr(handle, i);
			size_t len  = get_extmemlen(handle, i);
			if (base <= phy_addr && phy_addr < base + len)
				return (phy_addr - base) >> 6;
		}
		return (phy_addr - get_extmemBaseAddr(handle, 0)) >> 6;
	}

	return phy_addr;
}

int ddr_allocate(void* handle, uint64_t size, uint32_t ddr, struct addr* addr)
{
	if (!is_arch_set)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	addr->ddr_vaddr      = ddr_malloc(handle, ddr, size);
	addr->offset         = 0;
	addr->nbuff_conf_val = 0;

	if (addr->ddr_vaddr == NULL)
	{
		addr->phy_addr = 0;
		return vart_ml_error::SYSTEM_ERROR_MEM_ALLOC_FAILURE;
	}
	else
	{
		addr->phy_addr       = get_phy_addr(handle, addr->ddr_vaddr);
		addr->nbuff_conf_val = get_nbuff_conf_val(handle, addr->phy_addr);
	}

	return vart_ml_error::SUCCESS;
}

static void*
ddr_malloc_sub_impl(void* handle, void* parent_vaddr, size_t offset, size_t size, uint64_t parent_limit);

int
ddr_allocate_sub(void* handle, struct addr* parent_addr, uint64_t offset, uint64_t size, struct addr* addr)
{
	addr->ddr_vaddr =
	    ddr_malloc_sub_impl(handle, parent_addr->ddr_vaddr, offset, size, parent_addr->allocation_size);
	addr->offset         = 0;
	addr->nbuff_conf_val = 0;

	if (addr->ddr_vaddr == NULL)
	{
		addr->phy_addr = 0;
		return vart_ml_error::SYSTEM_ERROR_MEM_ALLOC_FAILURE;
	}
	else
	{
		addr->phy_addr       = get_phy_addr(handle, addr->ddr_vaddr);
		addr->nbuff_conf_val = get_nbuff_conf_val(handle, addr->phy_addr);
	}

	return vart_ml_error::SUCCESS;
}

// First-fit scan: returns the offset of the first gap in ddr_map[ddrIdx] large enough for size,
// or UINT64_MAX if none found.
static uint64_t ddr_find_free_offset(DEVMEMHandle* devmem_handle, size_t ddrIdx, size_t size)
{
	const uint64_t ddr_size  = get_extmemlen(devmem_handle, ddrIdx);
	uint64_t       candidate = 0;

	for (const auto& entry : devmem_handle->ddr_map[ddrIdx])
	{
		// Views are covered by their parent reservation.
		if (entry.second.allocation_references == 0)
			continue;

		// Validate the recorded range before adding its offset and size.
		if (entry.first > ddr_size || entry.second.size > ddr_size - entry.first)
			return UINT64_MAX;

		if (candidate <= entry.first && size <= entry.first - candidate)
			return candidate;

		// Advance past the owning allocation.
		const uint64_t end = entry.first + entry.second.size;
		if (end > candidate)
			candidate = end;
	}

	if (candidate <= ddr_size && size <= ddr_size - candidate)
		return candidate;

	return UINT64_MAX;
}

void* ddr_malloc(void* handle, size_t ddrIdx, size_t size)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> malloc_mutex_lock(devmem_mutex);

	constexpr size_t alignment = 256;
	if (size == 0 || size > std::numeric_limits<size_t>::max() - (alignment - 1))
	{
		vart_ml_log(LOG_ERR, "Invalid DDR allocation size: %zu bytes.\n", size);
		return NULL;
	}

	// Reserve the same aligned size in the gap scan and allocation record.
	const size_t aligned_size = (size + alignment - 1) & ~(alignment - 1);
	uint64_t     offset       = ddr_find_free_offset(devmem_handle, ddrIdx, aligned_size);

	if (offset == UINT64_MAX)
	{
		vart_ml_log(LOG_ERR,
		            "Error: Not enough space available in DDR %zu to allocate a buffer of %zu bytes.\n",
		            ddrIdx,
		            size);
		return NULL;
	}

	void* vaddr = (uint8_t*)devmem_handle->ddr[ddrIdx].base_vaddr + offset;

	ddr_coordinates new_coordinates;

	new_coordinates.ddr_idx           = ddrIdx;
	new_coordinates.offset            = offset;
	new_coordinates.allocation_offset = offset;

	devmem_handle->local_ddr_map[vaddr] = new_coordinates;

	ddr_block new_block;

	new_block.phy_addr              = get_extmemBaseAddr(handle, ddrIdx) + offset;
	new_block.size                  = aligned_size;
	new_block.requested_size        = size;
	new_block.pid                   = getpid();
	new_block.allocation_references = 1;

	devmem_handle->ddr_map[ddrIdx][offset] = new_block;

	return vaddr;
}

void* ddr_malloc_sub(void* handle, void* parent_vaddr, size_t offset, size_t size)
{
	return ddr_malloc_sub_impl(handle, parent_vaddr, offset, size, 0);
}

static void*
ddr_malloc_sub_impl(void* handle, void* parent_vaddr, size_t offset, size_t size, uint64_t parent_limit)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> malloc_mutex_lock(devmem_mutex);

	auto parent_itr = devmem_handle->local_ddr_map.find(parent_vaddr);
	if (parent_itr == devmem_handle->local_ddr_map.end() || parent_itr->second.references == 0)
	{
		vart_ml_log(LOG_ERR, "Parent vaddr not found in local_ddr_map.\n");
		return NULL;
	}

	const size_t   ddr_idx          = parent_itr->second.ddr_idx;
	const uint64_t parent_off       = parent_itr->second.offset;
	const uint64_t allocation_off   = parent_itr->second.allocation_offset;
	auto&          blocks           = devmem_handle->ddr_map[ddr_idx];
	auto           parent_block_itr = blocks.find(parent_off);
	auto           allocation_itr   = blocks.find(allocation_off);
	if (parent_block_itr == blocks.end() || allocation_itr == blocks.end())
	{
		vart_ml_log(LOG_ERR, "Parent buffer not found in ddr_map.\n");
		return NULL;
	}

	// An addr can distinguish views that start at the same pointer.
	const uint64_t parent_size =
	    std::min(parent_limit ? parent_limit : parent_block_itr->second.requested_size,
	             allocation_itr->second.requested_size - (parent_off - allocation_off));
	if (size == 0 || offset > parent_size || size > parent_size - offset)
	{
		vart_ml_log(LOG_ERR, "Sub-buffer [offset=%zu, size=%zu] overflows parent buffer.\n", offset, size);
		return NULL;
	}

	void*           sub_vaddr = (uint8_t*)parent_vaddr + offset;
	ddr_coordinates coordinates;
	coordinates.ddr_idx           = ddr_idx;
	coordinates.offset            = parent_off + offset;
	coordinates.allocation_offset = allocation_off;

	ddr_block block;
	block.phy_addr       = get_extmemBaseAddr(handle, ddr_idx) + coordinates.offset;
	block.requested_size = size;
	block.pid            = getpid();

	// Offset-zero and duplicate views share an address, but each owns a reference.
	const auto [block_itr, inserted_block] = blocks.try_emplace(coordinates.offset, block);
	try
	{
		const auto [view_itr, inserted_view] =
		    devmem_handle->local_ddr_map.try_emplace(sub_vaddr, coordinates);
		if (!inserted_view)
			++view_itr->second.references;
	}
	catch (...)
	{
		if (inserted_block)
			blocks.erase(block_itr);
		throw;
	}
	++allocation_itr->second.allocation_references;

	return sub_vaddr;
}

int ddr_free(void* handle, void* ddr_vaddr)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> free_mutex_lock(devmem_mutex);

	auto view_itr = devmem_handle->local_ddr_map.find(ddr_vaddr);
	if (view_itr == devmem_handle->local_ddr_map.end() || view_itr->second.references == 0)
		return vart_ml_error::SUCCESS;

	const size_t   ddr_idx        = view_itr->second.ddr_idx;
	const uint64_t offset         = view_itr->second.offset;
	const uint64_t allocation_off = view_itr->second.allocation_offset;
	auto&          blocks         = devmem_handle->ddr_map[ddr_idx];
	auto           allocation_itr = blocks.find(allocation_off);
	assert(allocation_itr != blocks.end() && allocation_itr->second.allocation_references != 0);

	--view_itr->second.references;
	--allocation_itr->second.allocation_references;
	if (offset != allocation_off && view_itr->second.references == 0)
	{
		blocks.erase(offset);
		devmem_handle->local_ddr_map.erase(view_itr);
	}

	// Keep the parent reserved, even if it was freed before its views.
	if (allocation_itr->second.allocation_references == 0)
	{
		void* parent_vaddr = (uint8_t*)ddr_vaddr - (offset - allocation_off);
		devmem_handle->local_ddr_map.erase(parent_vaddr);
		blocks.erase(allocation_itr);
	}

	return vart_ml_error::SUCCESS;
}

void ddr_sync_to_device(void* handle, void* buffer)
{
	(void)handle;
	(void)buffer;
}

void ddr_sync_from_device(void* handle, void* buffer)
{
	(void)handle;
	(void)buffer;
}

void* ddr_import_dma_buf(void* handle, int dma_fd, size_t size)
{
	(void)handle;
	(void)dma_fd;
	(void)size;
	return nullptr;
}

int ddr_export_buffer(void* handle, void* buffer)
{
	(void)handle;
	(void)buffer;
	return -1;
}

int wait_interrupt(void* handle, uint32_t ip_idx)
{
	(void)handle;
	(void)ip_idx;
	return vart_ml_error::SUCCESS;
}

int destroy_ip_context(void* handle)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> destroy_mutex_lock(devmem_mutex);

	// Preserve the backend while runners or tensor allocations still depend on it.
	for (const auto& ip : devmem_handle->ip)
		if (ip.connect_count != 0)
			return vart_ml_log_err_msg(vart_ml_error::IO_CONTEXT_IN_USE,
			                           "Cannot destroy DEVMEM context with active IP connections.\n");

	if (!devmem_handle->local_ddr_map.empty())
		return vart_ml_log_err_msg(vart_ml_error::IO_CONTEXT_IN_USE,
		                           "Cannot destroy DEVMEM context with live buffer allocations.\n");

	int err = vart_ml_error::SUCCESS;

	const auto record_error = [&](int cleanup_err) {
		if (err == vart_ml_error::SUCCESS)
			err = cleanup_err;
	};

	for (size_t ip_idx = 0; ip_idx < devmem_handle->ip.size(); ip_idx++)
		record_error(disconnect_ip_helper(devmem_handle->ip[ip_idx]));

	// Free all allocated ddr blocks
	for (auto local_ddr_itr = devmem_handle->local_ddr_map.begin();
	     local_ddr_itr != devmem_handle->local_ddr_map.end();)
	{
		size_t   ddr_idx = local_ddr_itr->second.ddr_idx;
		uint64_t offset  = local_ddr_itr->second.offset;

		auto ddr_itr = devmem_handle->ddr_map[ddr_idx].find(offset);
		if (ddr_itr != devmem_handle->ddr_map[ddr_idx].end())
			devmem_handle->ddr_map[ddr_idx].erase(ddr_itr);

		local_ddr_itr = devmem_handle->local_ddr_map.erase(local_ddr_itr);
	}

	for (const auto& region : devmem_handle->ddr)
		if (region.base_vaddr && munmap((void*)region.base_vaddr, region.size))
			record_error(vart_ml_log_err_msg(SYSTEM_ERROR_UNMAP_FAILURE, "munmap VART ML DDR.\n"));

	if (devmem_handle->noc.base_vaddr != NULL
	    && munmap((void*)devmem_handle->noc.base_vaddr, devmem_handle->noc.size))
		record_error(vart_ml_log_err_msg(SYSTEM_ERROR_UNMAP_FAILURE, "munmap NOC.\n"));

	if (close(npufd))
		record_error(vart_ml_log_err_msg(FILE_ACCESS_CLOSE_FAILURE, "Can not close /dev/mem.\n"));

	npufd               = -1;
	is_peripheral_ready = false;
	is_arch_set         = false;

	if (devmem_handle)
		delete devmem_handle;

	return err;
}

void print_fpga_info(void* handle, uint32_t ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	auto&         fpga_info     = devmem_handle->ip[ip_idx].fpga_info;

	if (fpga_info.empty())
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	return print_fpga_info(fpga_info);
}

unsigned int get_ip_fpga_info_attribute(void* handle, uint32_t ip_idx, char* attr)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	auto&         fpga_info     = devmem_handle->ip[ip_idx].fpga_info;

	if (fpga_info.empty())
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	// Preserve zero for attributes absent from older FPGA metadata.
	if (fpga_info.find(attr) == fpga_info.end())
		return 0;

	uint32_t  value;
	const int err = get_fpga_info_uint32(fpga_info, attr, value);
	if (err)
		throw std::runtime_error(vart_ml_error::exception_message(err));
	return value;
}

char* get_boardname(void* handle, uint32_t ip_idx)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;
	auto&         fpga_info     = devmem_handle->ip[ip_idx].fpga_info;

	if (fpga_info.empty())
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	static char boardname[64];
	std::snprintf(boardname, sizeof(boardname), "%s", fpga_info["general.boardName"].c_str());
	return boardname;
}

size_t get_extmemlen(void* handle, size_t extmemIdx)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	return devmem_handle->ddr[extmemIdx].size;
}

size_t get_ddr_free_bytes(void* handle, size_t ddrIdx)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	std::lock_guard<std::mutex> lock(devmem_mutex);

	size_t   total      = get_extmemlen(handle, ddrIdx);
	size_t   free_bytes = 0;
	uint64_t cursor     = 0;

	for (const auto& entry : devmem_handle->ddr_map[ddrIdx])
	{
		// Views are covered by their parent reservation.
		if (entry.second.allocation_references == 0)
			continue;

		if (entry.first > cursor)
			free_bytes += entry.first - cursor;
		cursor = entry.first + entry.second.size;
	}
	if (total > cursor)
		free_bytes += total - cursor;

	return free_bytes;
}

size_t get_noclen(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	return ((DEVMEMHandle*)handle)->noc.size;
}

size_t get_nbddrs(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	return devmem_handle->ddr.size();
}

size_t get_nbextmems(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	return get_nbddrs(handle);
}

size_t get_extmemBaseAddr(void* handle, size_t extmemIdx)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	return devmem_handle->ddr[extmemIdx].phy_addr;
}

int get_fpgafamily(void* handle, enum FpgaFamily* family)
{
	(void)handle;

	if (!is_peripheral_ready)
		return vart_ml_error::CONFIG_MISSING_PERIPHERALS;

	*family = l_family;
	return vart_ml_error::SUCCESS;
}

int get_architecture(void* handle, enum FpgaArchitecture* arch)
{
	(void)handle;

	if (!is_arch_set)
		return vart_ml_error::CONFIG_MISSING_FPGA_INFO;

	*arch = l_arch;

	return vart_ml_error::SUCCESS;
}

void print_resource_info(void* handle)
{
	DEVMEMHandle* devmem_handle = (DEVMEMHandle*)handle;

	// Print top border
	printf("╔═══════════════════════════════════════════════════════════════════════════════════════╗\n");

	// Print mode title
	printf("║%-87s║\n", "                                   DEVMEM MODE");

	// Print separator after title
	printf("╠══════════════════════╦════════════════════╦════════════════════╦══════════════════════╣\n");

	// Print table header
	printf("║ %-20s ║ %-18s ║ %-18s ║ %-20s ║\n", "NAME", "ADDRESS", "SIZE", "ATTRIBUTE");

	// Print separator
	printf("╠══════════════════════╬════════════════════╬════════════════════╬══════════════════════╣\n");

	// Print DDR resources
	for (size_t i = 0; i < devmem_handle->ddr.size(); i++)
	{
		char name[32];
		snprintf(name, sizeof(name), "ddr_%zu", i);
		printf("║ %-20s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       name,
		       devmem_handle->ddr[i].phy_addr,
		       devmem_handle->ddr[i].size,
		       "-");
	}

	// Print NOC resource
	if (devmem_handle->noc.size > 0)
	{
		printf("║ %-20s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       "noc",
		       devmem_handle->noc.phy_addr,
		       devmem_handle->noc.size,
		       "-");
	}

	// Print IP resources
	for (size_t i = 0; i < devmem_handle->ip.size(); i++)
	{
		char ip_name[32];
		snprintf(ip_name, sizeof(ip_name), "ip_%zu", i);

		// Print IP header
		printf("║ %-20s ║ %-18s ║ %-18s ║ %-20s ║\n", ip_name, "-", "-", "-");

		// Print kernel_name
		printf("║   %-18s ║ %-18s ║ %-18s ║ %-20s ║\n",
		       "kernel_name",
		       "-",
		       "-",
		       devmem_handle->ip[i].kernel_name.c_str());

		// Print timestamp
		char timestamp_str[32];
		snprintf(timestamp_str, sizeof(timestamp_str), "0x%08x", devmem_handle->ip[i].timestamp);
		printf("║   %-18s ║ %-18s ║ %-18s ║ %-20s ║\n", "timestamp", "-", "-", timestamp_str);

		// Print ctrlbus
		printf("║   %-18s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       "ctrlbus",
		       devmem_handle->ip[i].ctrlbus.phy_addr,
		       devmem_handle->ip[i].ctrlbus.size,
		       "-");
	}

	// Print bottom border
	printf("╚══════════════════════╩════════════════════╩════════════════════╩══════════════════════╝\n");
}
