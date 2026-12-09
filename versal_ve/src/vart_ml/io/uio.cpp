/**
 * @file embedded_api_implem_uio.cpp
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
#include <cassert>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <glob.h>
#include <libudev.h>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "uio.h"
#include "utils/fpga_info.h"
#include "utils/log.h"
#include "utils/npu_reg.h"
#include "utils/shell.h"

#define DEFAULT_IP_NAME "npu"
#define FAMILYPATH      "/proc/device-tree/model"
#define NPUVERSION      2.0

#define UIO_OFF(i, pagesize) (i * pagesize)

#define STRINGTOUL(x) (parse_uint(x))

static std::string ddr_name;
static std::string noc_name;
static std::string memtiles_name;

static float            l_version;
static FpgaFamily       l_family;
static FpgaArchitecture l_arch;

static std::vector<std::string>   ips_name;
static std::map<std::string, int> uiofd;
static std::shared_mutex          uio_mutex;
static bool                       is_peripheral_ready = false;
static bool                       is_memtile_ready    = false;
static bool                       is_arch_set         = false;

typedef struct
{
	std::string name;
	size_t      index;
	size_t      addr;
	size_t      offset;
	size_t      size;
} uio_map;

typedef struct
{
	volatile void* base_vaddr;
	size_t         phy_addr;
	size_t         size;
} mem_desc;

/* M_AXI_HPM0_FPD is 128-bit, but CTRLBus is 32-bit. Supporting accesses not
   aligned to 128 bits would be too costly, so we simply drop the two least
   significant bits of the offset. Therefore, CTRLBus offsets have to be
   multiplied by 4, which is done implicitly by pointer arithmetic when
   indexing ctrlbus_base since it is an uint32_t*.
*/
typedef struct
{
	uint32_t                           timestamp;
	std::string                        kernel_name;
	mem_desc                           ctrlbus;
	bool                               is_pp;
	std::map<std::string, std::string> fpga_info;
	int32_t                            connect_count;
} ip_handle;

typedef struct
{
	size_t   ddr_idx;
	uint64_t offset;
	uint64_t allocation_offset;
	size_t   requested_size;
	size_t   references = 1;
} ddr_coordinates;

typedef struct
{
	uint64_t pid;
	uint64_t phy_addr;
	uint64_t reserved_size = 0;
	// Parent reservations count the allocation and every live view.
	size_t allocation_references = 0;
} ddr_block;

typedef struct
{
	std::vector<mem_desc>            memtiles;
	mem_desc                         noc{};
	std::vector<mem_desc>            ddr;
	std::vector<ip_handle>           ip;
	std::map<void*, ddr_coordinates> local_ddr_map;
	std::map<uint64_t, ddr_block>    ddr_map[MAXDDRS];
} UIOHandle;

static mem_desc devicetree_memtiles;

static size_t ddr_mapping_remaining(const UIOHandle& handle, const void* ptr)
{
	const auto address = reinterpret_cast<uintptr_t>(ptr);
	for (const auto* regions : { &handle.ddr, &handle.memtiles })
		for (const auto& region : *regions)
		{
			const auto start = reinterpret_cast<uintptr_t>(region.base_vaddr);
			if (address >= start && address - start < region.size)
				return region.size - (address - start);
		}

	return 0;
}

static bool
mapped_ddr_address(const UIOHandle& handle, const void* ptr, size_t size, uint64_t& physical_address)
{
	const auto address = reinterpret_cast<uintptr_t>(ptr);
	for (const auto& region : handle.ddr)
	{
		const auto start = reinterpret_cast<uintptr_t>(region.base_vaddr);
		if (address >= start && address - start < region.size && size <= region.size - (address - start))
		{
			const size_t offset = address - start;
			if (offset > UINT64_MAX - region.phy_addr)
				return false;
			physical_address = static_cast<uint64_t>(region.phy_addr) + offset;
			return true;
		}
	}
	return false;
}

static bool disjoint_ddr_ranges(const UIOHandle& handle, const void* src, const void* dst, size_t size)
{
	uint64_t src_address;
	uint64_t dst_address;
	if (!mapped_ddr_address(handle, src, size, src_address)
	    || !mapped_ddr_address(handle, dst, size, dst_address))
		return false;
	return std::max(src_address, dst_address) - std::min(src_address, dst_address) >= size;
}

static constexpr size_t ddr_line_size = 64;

#if defined(__aarch64__) && defined(__ARM_NEON)
// The mapped side is line-aligned and size is a multiple of the DDR line size.
static void copy_ddr_lines(uint8_t* dst, const uint8_t* src, size_t size)
{
	for (size_t offset = 0; offset < size; offset += ddr_line_size)
		vst1q_u8_x4(dst + offset, vld1q_u8_x4(src + offset));
}

// The caller splits off partial lines so the DDR source is aligned for these loads.
static bool try_read_ddr_lines(uint8_t* dst, const uint8_t* src, size_t head, size_t bulk_end)
{
	constexpr size_t group_size = 4 * ddr_line_size;
	if (bulk_end - head < group_size)
		return false;

	// Fixed-size copies let the compiler use paired loads on ZynqMP.
	if (l_family == ZYNQ)
	{
		for (size_t offset = head; offset < bulk_end; offset += ddr_line_size)
			memcpy(dst + offset, src + offset, ddr_line_size);
		return true;
	}

	// Load several DDR lines before issuing the CPU stores.
	size_t offset = head;
	for (; bulk_end - offset >= group_size; offset += group_size)
	{
		const auto line0 = vld1q_u8_x4(src + offset);
		const auto line1 = vld1q_u8_x4(src + offset + ddr_line_size);
		const auto line2 = vld1q_u8_x4(src + offset + 2 * ddr_line_size);
		const auto line3 = vld1q_u8_x4(src + offset + 3 * ddr_line_size);
		vst1q_u8_x4(dst + offset, line0);
		vst1q_u8_x4(dst + offset + ddr_line_size, line1);
		vst1q_u8_x4(dst + offset + 2 * ddr_line_size, line2);
		vst1q_u8_x4(dst + offset + 3 * ddr_line_size, line3);
	}
	copy_ddr_lines(dst + offset, src + offset, bulk_end - offset);
	return true;
}
#else
static void copy_ddr_lines(uint8_t* dst, const uint8_t* src, size_t size) { memcpy(dst, src, size); }

static bool try_read_ddr_lines(uint8_t*, const uint8_t*, size_t, size_t) { return false; }
#endif

static float get_devicetree_version(float* version)
{
	std::string path = "/proc/device-tree/" + std::string(DEFAULT_IP_NAME);

	if (l_family == VERSAL)
		path += "_versal_devicetree_info/version";
	else
		path += "_zynqmp_devicetree_info/version";

	FILE* f;
	if ((f = fopen(path.c_str(), "r")) == NULL)
		return vart_ml_log_err_msg(FILE_ACCESS_OPEN_FAILURE, "Failed to open %s.\n", path.c_str());

	if (fscanf(f, "%f", &(*version)) <= 0)
	{
		fclose(f);
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE,
		                           "Failed to retrieve version from device tree.\n");
	}

	fclose(f);

	return SUCCESS;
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

static int open_all_npu_uio(void) // std::map<std::string, int>& uiofd)
{
	std::string devpath = "/dev/";

	std::string name(DEFAULT_IP_NAME);
	if (l_family == VERSAL)
		name += "_versal";
	else
		name += "_zynqmp";

	std::string pp_name("pp");
	if (l_family == VERSAL)
		pp_name += "_versal";
	else
		pp_name += "_zynqmp";

	std::vector<std::string> uio_list;
	for (const auto& map : std::filesystem::directory_iterator(devpath))
	{
		if (map.path().string().find(name) != std::string::npos
		    || map.path().string().find(pp_name) != std::string::npos)
			uio_list.push_back(map.path().string().substr(devpath.size()));
	}

	for (auto& uio : uio_list)
		if ((uiofd[uio] = open((devpath + uio).c_str(), O_RDWR, O_SYNC)) == -1)
			return vart_ml_log_err_msg(
			    FILE_ACCESS_OPEN_FAILURE, "Failed to open %s\n", (devpath + uio).c_str());

	return SUCCESS;
}

static int get_devicetree_uio_maps(int fd, std::string keyword, std::vector<uio_map>& uio_maps)
{
	struct stat statbuf;
	if (fstat(fd, &statbuf))
		return vart_ml_log_err_msg(FILE_ACCESS_REFERENCE_FAILURE, "fstat failure\n");

	std::unique_ptr<struct udev, decltype(&udev_unref)> udev(udev_new(), udev_unref);
	if (!udev)
		return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_CREATION_FAILURE, "udev_new() failed.\n");

	std::unique_ptr<udev_device, decltype(&udev_device_unref)> dev(
	    udev_device_new_from_devnum(udev.get(), 'c', statbuf.st_rdev), udev_device_unref);
	if (!dev)
		return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_CREATION_FAILURE,
		                           "udev_device_new_from_devnum() failure for %s.\n",
		                           keyword.c_str());

	const char* syspath_cstr = udev_device_get_syspath(dev.get());
	if (syspath_cstr == NULL)
		return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_CREATION_FAILURE,
		                           "udev_device_get_syspath() failure for %s.\n",
		                           keyword.c_str());

	std::string syspath = syspath_cstr;

	std::error_code                           fs_error;
	const std::filesystem::directory_iterator maps(syspath + "/maps", fs_error);
	if (fs_error)
		return vart_ml_log_err_msg(
		    DEVICE_ARG_NOT_FOUND_IN_DEV_TREE, "No UIO maps for %s.\n", keyword.c_str());

	std::vector<std::string> map_list;
	for (const auto& map : maps)
		map_list.push_back(map.path().string().substr(syspath.size() + 1));

	std::sort(map_list.begin(), map_list.end());

	for (auto& m : map_list)
	{
		uio_map                    tmp;
		constexpr std::string_view map_prefix = "maps/map";
		if (!m.starts_with(map_prefix))
			continue;
		const auto end               = m.data() + m.size();
		const auto [parsed_end, err] = std::from_chars(m.data() + map_prefix.size(), end, tmp.index);
		if (err != std::errc{} || parsed_end != end)
			continue;

		const char* name = udev_device_get_sysattr_value(dev.get(), std::string(m + "/name").c_str());
		if (!name || !*name)
			return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_GET_ATTR_FAILURE,
			                           "udev_device_get_sysattr_value() failure.\n");

		tmp.name = name;
		if (tmp.name.find(keyword) == std::string::npos)
			continue;

		const char* addrattr = udev_device_get_sysattr_value(dev.get(), std::string(m + "/addr").c_str());
		if (addrattr == NULL)
			return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_GET_ATTR_FAILURE,
			                           "udev_device_get_sysattr_value() failure.\n");

		tmp.addr = parse_uint(addrattr);

		const char* offsetattr = udev_device_get_sysattr_value(dev.get(), std::string(m + "/offset").c_str());
		if (offsetattr == NULL)
			return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_GET_ATTR_FAILURE,
			                           "udev_device_get_sysattr_value() failure.\n");

		tmp.offset = parse_uint(offsetattr);

		const char* sizeattr = udev_device_get_sysattr_value(dev.get(), std::string(m + "/size").c_str());
		if (sizeattr == NULL)
			return vart_ml_log_err_msg(SYSTEM_ERROR_UDEV_GET_ATTR_FAILURE,
			                           "udev_device_get_sysattr_value() failure.\n");

		tmp.size = parse_uint(sizeattr);

		uio_maps.push_back(tmp);
	}

	if (uio_maps.empty())
		return vart_ml_log_err_msg(DEVICE_ARG_NOT_FOUND_IN_DEV_TREE, "No %s UIO maps.\n", keyword.c_str());

	return SUCCESS;
}

int create_ip_context(void** handle)
{
	std::unique_ptr<UIOHandle, decltype(&destroy_ip_context)> uio_handle(new UIOHandle, destroy_ip_context);

	int err = get_devicetree_fpgafamily(&l_family);
	if (err)
		return err;

	err = get_devicetree_version(&l_version);
	if (err)
		return err;

	if ((int)l_version != (int)NPUVERSION)
		return vart_ml_log_err_msg(
		    vart_ml_error::SYSTEM_ERROR_VART_ML_VERSION,
		    "VART ML version (%.1f) and device-tree version (%.1f) are too far apart.\n",
		    NPUVERSION,
		    l_version);
	else if (l_version != (float)NPUVERSION)
		vart_ml_log(LOG_WARN,
		            "VART ML version (%.1f) and device-tree version (%.1f) are different but we can still "
		            "proceed\n",
		            NPUVERSION,
		            l_version);

	err = open_all_npu_uio();
	if (err)
		return err;

	/* Select the root name used to look for the IPs */
	std::string ip_name(DEFAULT_IP_NAME);
	if (l_family == VERSAL)
		ip_name += "_versal";
	else
		ip_name += "_zynqmp";

	std::string pp_name("pp");
	if (l_family == VERSAL)
		pp_name += "_versal";
	else
		pp_name += "_zynqmp";

	ddr_name      = ip_name + "_ddr";
	noc_name      = ip_name + "_noc";
	memtiles_name = ip_name + "_memtiles";
	ips_name.clear();
	for (auto& uio : uiofd)
		if (uio.first != ddr_name && uio.first != noc_name && uio.first != memtiles_name)
			ips_name.push_back(uio.first);

	const long pagesize = sysconf(_SC_PAGESIZE);
	if (pagesize == -1)
		return vart_ml_log_err(vart_ml_error::SYSTEM_CONFIG_BAD_PAGE_SIZE);

	uio_handle->ip.reserve(ips_name.size());
	for (auto& name : ips_name)
	{
		std::vector<uio_map> ctrlbus_map;

		bool pp_bus = name.find(pp_name) != std::string::npos;

		err = get_devicetree_uio_maps(uiofd[name], (pp_bus) ? "pp_bus" : "ctrlbus", ctrlbus_map);
		if (err)
			return err;

		if (ctrlbus_map.size() > 1)
			return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNEXPECTED_ARG_VALUE,
			                           "Too many %s maps for IP %s.\n",
			                           (pp_bus) ? "pp_bus" : "ctrlbus",
			                           name.c_str());

		ip_handle ip;
		ip.kernel_name      = name;
		ip.ctrlbus.phy_addr = ctrlbus_map[0].addr;
		ip.ctrlbus.size     = ctrlbus_map[0].size;

		ip.ctrlbus.base_vaddr = (volatile void*)mmap(NULL,
		                                             ip.ctrlbus.size,
		                                             PROT_READ | PROT_WRITE,
		                                             MAP_SHARED,
		                                             uiofd[name],
		                                             UIO_OFF(ctrlbus_map[0].index, pagesize));

		if (ip.ctrlbus.base_vaddr == MAP_FAILED)
			return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_MMAP_FAILURE,
			                           "Failed to mmap %s.\n",
			                           (pp_bus) ? "pp_bus" : "ctrlbus");

		ip.timestamp     = ((volatile uint32_t*)(ip.ctrlbus.base_vaddr))[0];
		ip.is_pp         = pp_bus;
		ip.connect_count = 0;

		uio_handle->ip.push_back(std::move(ip));
	}

	*handle = uio_handle.release();

	return vart_ml_error::SUCCESS;
}

static int disconnect_ip_helper(ip_handle& ip)
{
	int err = vart_ml_error::SUCCESS;
	if (munmap((void*)ip.ctrlbus.base_vaddr, ip.ctrlbus.size))
		err = vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap CtrlBus.\n");

	auto uio = uiofd.find(ip.kernel_name);
	if (uio == uiofd.end())
	{
		int close_err = vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_NOT_FOUND,
		                                    "Failed to find hook to /dev/%s in uio file descriptor list\n",
		                                    ip.kernel_name.c_str());
		return err ? err : close_err;
	}

	if (close(uio->second))
	{
		int close_err = vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_CLOSE_FAILURE, "Failed to close /dev/%s\n", uio->first.c_str());
		if (err == vart_ml_error::SUCCESS)
			err = close_err;
	}
	uiofd.erase(uio);

	return err;
}

int disconnect_ip(void* handle, uint32_t ip_idx)
{
	std::lock_guard disconnect_ip_mutex_lock(uio_mutex);

	uint32_t nb_ip = get_nb_ip(handle);
	if (ip_idx >= nb_ip)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%u)\n",
		                           ip_idx,
		                           nb_ip);

	UIOHandle* uio_handle = (UIOHandle*)handle;
	auto&      ip         = uio_handle->ip[ip_idx];

	if (ip.connect_count <= 0)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "Unexpected IP connection counter (%d). Disconnect operation failed.\n",
		                           ip.connect_count);

	--ip.connect_count;

	return vart_ml_error::SUCCESS;
}

static bool refine_memtiles_layout(void* handle)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	for (auto& ip : uio_handle->ip)
	{
		auto& fpga_info = ip.fpga_info;
		if (!fpga_info.empty() && fpga_info.contains("noc.memtileBaseAddresses")
		    && fpga_info.contains("noc.memtileSize"))
		{
			std::vector<size_t> memtiles_addr = convertToVector(fpga_info["noc.memtileBaseAddresses"]);
			std::vector<size_t> memtiles_size = convertToVector(fpga_info["noc.memtileSize"]);

			if (memtiles_addr.size() != memtiles_size.size())
			{
				vart_ml_log(LOG_WARN,
				            "Fpga info of IP %s (0x%x) malformed: memtiles base address "
				            "count and memtile "
				            "size count do not match. Continuing anyways.\n",
				            ip.kernel_name.c_str(),
				            ip.timestamp);
				continue;
			}

			std::vector<mem_desc> memtiles;
			memtiles.reserve(memtiles_addr.size());
			const auto& memtile_mapping = devicetree_memtiles;
			for (size_t i = 0; i < memtiles_addr.size(); i++)
			{
				const auto address = memtiles_addr[i];
				if (address < memtile_mapping.phy_addr)
					break;
				const auto offset = address - memtile_mapping.phy_addr;
				if (offset >= memtile_mapping.size || memtiles_size[i] == 0
				    || memtiles_size[i] > (memtile_mapping.size - offset) / sizeof(uint32_t))
					break;
				memtiles.push_back({ (uint8_t*)memtile_mapping.base_vaddr + offset,
				                     address,
				                     memtiles_size[i] * sizeof(uint32_t) });
			}
			if (memtiles.empty() || memtiles.size() != memtiles_addr.size())
			{
				vart_ml_log(LOG_WARN,
				            "Invalid MemTiles layout for IP %s (0x%x).\n",
				            ip.kernel_name.c_str(),
				            ip.timestamp);
				continue;
			}
			uio_handle->memtiles = std::move(memtiles);

			return true;
		}
	}

	return false;
}

static int setup_memtiles(void* handle)
{
	if (is_memtile_ready || (l_arch != FpgaArchitecture::AIEML_V1C && l_arch != FpgaArchitecture::AIEML_V2A))
		return vart_ml_error::SUCCESS;

	auto it = uiofd.find(memtiles_name);
	if (it == uiofd.end())
	{
		vart_ml_log(LOG_WARN, "No memtiles UIO device found, skip memtile memory mapping\n");
		return vart_ml_error::SUCCESS;
	}

	int                  memtiles_fd = it->second;
	std::vector<uio_map> memtile_map;

	int err = get_devicetree_uio_maps(memtiles_fd, "memtiles", memtile_map);
	if (err || memtile_map.empty())
	{
		vart_ml_log(LOG_WARN, "Failed to get MemTiles length, skip memtile memory mapping\n");
		return vart_ml_error::SUCCESS;
	}

	const long pagesize = sysconf(_SC_PAGESIZE);
	if (pagesize == -1)
		return vart_ml_log_err(vart_ml_error::SYSTEM_CONFIG_BAD_PAGE_SIZE);

	devicetree_memtiles.phy_addr = memtile_map[0].addr;
	devicetree_memtiles.size     = memtile_map[0].size;
	/*
	 * The memtile area is allocated as a single block for now.
	 * fpga_info is required to have a fine-grained view of all the
	 * memtile chunks.
	 */
	devicetree_memtiles.base_vaddr = (volatile void*)mmap(NULL,
	                                                      devicetree_memtiles.size,
	                                                      PROT_READ | PROT_WRITE,
	                                                      MAP_SHARED,
	                                                      memtiles_fd,
	                                                      UIO_OFF(memtile_map[0].index, pagesize));
	if (devicetree_memtiles.base_vaddr == MAP_FAILED)
	{
		devicetree_memtiles = {};
		vart_ml_log(LOG_WARN, "Failed to mmap MemTiles, skip memtile memory mapping\n");
		return vart_ml_error::SUCCESS;
	}

	const auto unmap = [](mem_desc* region) {
		if (munmap((void*)region->base_vaddr, region->size))
			vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap MEMTILES.\n");
		*region = {};
	};
	std::unique_ptr<mem_desc, decltype(unmap)> mapping(&devicetree_memtiles, unmap);
	is_memtile_ready = refine_memtiles_layout(handle);
	if (is_memtile_ready)
		mapping.release();
	return vart_ml_error::SUCCESS;
}

static int parse_ip_fpga_info(void* handle, uint32_t ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	auto& ip = uio_handle->ip[ip_idx];

	if (!ip.is_pp)
	{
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
		if (is_peripheral_ready)
		{
			if (family != l_family)
				return vart_ml_log_err_msg(
				    vart_ml_error::CONFIG_UNEXPECTED_FPGA_FAMILY,
				    "FPGA INFO family %s (general.family) differs from device tree family %s.\n",
				    family_info.c_str(),
				    stringFromFpgaFamily(l_family));
		}

		// Set architecture
		if (!is_arch_set)
		{
			std::string arch_info = fpga_info["general.architecture"];
			if (arch_info != "V1" && arch_info != "V2" && arch_info != "AIEML_V1C"
			    && arch_info != "AIEML_V2A")
				return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARCH_FAMILY,
				                           "Unknown FPGA architecture %s (general.architecture).\n",
				                           arch_info.c_str());

			l_arch      = stringToArch(arch_info.c_str());
			is_arch_set = true;
		}
	}

	return vart_ml_error::SUCCESS;
}

// Caller holds uio_mutex; the control bus is mapped during context creation.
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
	std::lock_guard connect_ip_mutex_lock(uio_mutex);

	const uint32_t nb_ip = get_nb_ip(handle);
	if (ip_idx >= nb_ip)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%u)\n",
		                           ip_idx,
		                           nb_ip);

	auto& ip = ((UIOHandle*)handle)->ip[ip_idx];

	if (ip.fpga_info.empty())
	{
		int err = parse_ip_fpga_info(handle, ip_idx);
		if (err)
			return err;
	}

	int err = setup_memtiles(handle);
	if (err)
		return err;

	if (ip.connect_count == 0 && is_peripheral_ready && !ip.is_pp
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
		set_ddr_base_address(handle, ip_idx, ((UIOHandle*)handle)->ddr, mctrl_ddr_id);
	}

	ip.connect_count++;

	return vart_ml_error::SUCCESS;
}

int connect_peripherals(void* handle)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard connect_peripherals_mutex_lock(uio_mutex);

	// Mmap resources (ddr, noc, memtile) if not yet done.
	if (!is_peripheral_ready)
	{
		const long pagesize = sysconf(_SC_PAGESIZE);
		if (pagesize == -1)
			return vart_ml_log_err(vart_ml_error::SYSTEM_CONFIG_BAD_PAGE_SIZE);

		std::vector<uio_map> ddr_map;
		std::vector<uio_map> noc_map;

		// Discover DDR and NOC layout before mapping either resource.
		if (!uiofd.contains(ddr_name))
			return vart_ml_log_err_msg(
			    FILE_ACCESS_NOT_FOUND, "Missing UIO device /dev/%s.\n", ddr_name.c_str());
		int err = get_devicetree_uio_maps(uiofd[ddr_name], "ddr", ddr_map);
		if (err)
			return err;
		if (ddr_map.size() > MAXDDRS)
			return vart_ml_log_err_msg(DEVICE_BAD_DDR_INDEX, "Too many DDR maps (%zu).\n", ddr_map.size());

		if (l_family == VERSAL)
		{
			if (!uiofd.contains(noc_name))
				return vart_ml_log_err_msg(
				    FILE_ACCESS_NOT_FOUND, "Missing UIO device /dev/%s.\n", noc_name.c_str());
			err = get_devicetree_uio_maps(uiofd[noc_name], "noc", noc_map);
			if (err)
				return err;
		}

		std::vector<mem_desc> ddr;
		ddr.reserve(ddr_map.size());
		for (size_t i = 0; i < ddr_map.size(); i++)
		{
			mem_desc ddr_desc;
			ddr_desc.size       = ddr_map[i].size;
			ddr_desc.phy_addr   = ddr_map[i].addr;
			ddr_desc.base_vaddr = (volatile void*)mmap(NULL,
			                                           ddr_map[i].size,
			                                           PROT_READ | PROT_WRITE,
			                                           MAP_SHARED,
			                                           uiofd[ddr_name],
			                                           UIO_OFF(ddr_map[i].index, pagesize));
			if (ddr_desc.base_vaddr == MAP_FAILED)
			{
				err = vart_ml_log_err_msg(
				    vart_ml_error::SYSTEM_ERROR_MMAP_FAILURE, "Failed to mmap DDR %zu.\n", i);
				break;
			}

			ddr.push_back(std::move(ddr_desc));
		}

		/* NOC is only mapped on Versal */
		if (!err && l_family == VERSAL)
		{
			uio_handle->noc.size       = noc_map[0].size;
			uio_handle->noc.phy_addr   = noc_map[0].addr;
			uio_handle->noc.base_vaddr = (volatile void*)mmap(NULL,
			                                                  noc_map[0].size,
			                                                  PROT_READ | PROT_WRITE,
			                                                  MAP_SHARED,
			                                                  uiofd[noc_name],
			                                                  UIO_OFF(noc_map[0].index, pagesize));
			if (uio_handle->noc.base_vaddr == MAP_FAILED)
			{
				uio_handle->noc = {};
				err = vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_MMAP_FAILURE, "Failed to mmap NOC.\n");
			}
		}

		if (err)
		{
			for (const auto& region : ddr)
				if (munmap((void*)region.base_vaddr, region.size))
					vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap VART ML DDR.\n");
			return err;
		}

		uio_handle->ddr     = std::move(ddr);
		is_peripheral_ready = true;
	}

	return vart_ml_error::SUCCESS;
}

int get_ip_from_timestamp(void* handle, uint32_t timestamp, uint32_t* ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	for (size_t i = 0; i < uio_handle->ip.size(); i++)
		if (timestamp == uio_handle->ip[i].timestamp)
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
	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (ip_idx >= uio_handle->ip.size())
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNEXPECTED_ARG_VALUE,
		                           "Requested IP index %u exceeds IP count (%zu).\n",
		                           ip_idx,
		                           uio_handle->ip.size());

	*timestamp = uio_handle->ip[ip_idx].timestamp;

	return vart_ml_error::SUCCESS;
}

int get_ip(void* handle, bool is_pp, uint32_t* ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (get_nb_ip(handle) > 1 || get_nb_pp(handle) > 1)
		return vart_ml_log_err_msg(
		    vart_ml_error::DEVICE_UNEXPECTED_ARG_VALUE,
		    "There is more than one %s IP in the device list. Unable to make selection.\n",
		    is_pp ? "PP" : "NPU");

	for (size_t i = 0; i < uio_handle->ip.size(); i++)
		if (is_pp == uio_handle->ip[i].is_pp)
		{
			*ip_idx = i;
			return vart_ml_error::SUCCESS;
		}

	return vart_ml_log_err_msg(vart_ml_error::DEVICE_UNSUPPORTED_FEATURE,
	                           "Failed to find %s IP in the device list.\n",
	                           is_pp ? "a PP" : "an NPU");
}

uint32_t get_nb_ip(void* handle)
{
	size_t nb_ip = 0;

	UIOHandle* uio_handle = (UIOHandle*)handle;
	for (auto& ip : uio_handle->ip)
		if (!ip.is_pp)
			nb_ip++;

	return nb_ip;
}

uint32_t get_nb_pp(void* handle)
{
	size_t nb_pp = 0;

	UIOHandle* uio_handle = (UIOHandle*)handle;
	for (auto& ip : uio_handle->ip)
		if (ip.is_pp)
			nb_pp++;

	return nb_pp;
}

int get_ip_is_pp(void* handle, uint32_t ip_idx, bool* is_pp)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (ip_idx >= uio_handle->ip.size())
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNEXPECTED_ARG_VALUE,
		                           "IP index (%u) exceeds IP count (%zu)\n",
		                           ip_idx,
		                           uio_handle->ip.size());

	*is_pp = uio_handle->ip[ip_idx].is_pp;
	return vart_ml_error::SUCCESS;
}

uint32_t read_register(void* handle, uint32_t offset, uint32_t ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	return ((volatile uint32_t*)(uio_handle->ip[ip_idx].ctrlbus.base_vaddr))[offset];
}

void write_register(void* handle, uint32_t offset, uint32_t data, uint32_t ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	((volatile uint32_t*)(uio_handle->ip[ip_idx].ctrlbus.base_vaddr))[offset] = data;
}

// Split at DDR line boundaries so partial copies touch only the requested bytes.
static bool
copy_ddr_bytes(const UIOHandle& handle, uint8_t* dst, const uint8_t* src, size_t size, bool read_from_ddr)
{
	const auto*  buf             = read_from_ddr ? dst : src;
	const size_t other_remaining = ddr_mapping_remaining(handle, buf);
	if (other_remaining != 0 && size > other_remaining)
		return false;

	const auto*             ddr         = read_from_ddr ? src : dst;
	const size_t            ddr_offset  = reinterpret_cast<uintptr_t>(ddr) % ddr_line_size;
	const bool              same_offset = reinterpret_cast<uintptr_t>(buf) % ddr_line_size == ddr_offset;
	const size_t            head        = std::min((ddr_line_size - ddr_offset) % ddr_line_size, size);
	const size_t            bulk_end    = head + (size - head) / ddr_line_size * ddr_line_size;
	volatile uint8_t*       byte_dst    = dst;
	const volatile uint8_t* byte_src    = src;
	size_t                  copied      = 0;

	for (; copied < head; ++copied)
		byte_dst[copied] = byte_src[copied];

	if (read_from_ddr && other_remaining == 0 && try_read_ddr_lines(dst, src, head, bulk_end))
		copied = bulk_end;

	// Staging aligned CPU-to-DDR writes pays off at 64 KiB.
	constexpr size_t min_staged_write_size = 64 * 1024;
	const bool       stage_aligned_write =
	    !read_from_ddr && same_offset && bulk_end - head >= min_staged_write_size && other_remaining == 0;
	if (copied != bulk_end && same_offset && !stage_aligned_write)
	{
		memcpy(dst + head, src + head, bulk_end - head);
		copied = bulk_end;
	}
	else if (copied != bulk_end)
	{
		alignas(ddr_line_size) uint8_t scratch[4096];
		if (other_remaining == 0)
		{
			// Stage ordinary CPU buffers so the copy uses aligned accesses on the mapped side.
			while (copied < bulk_end)
			{
				const size_t chunk = std::min(sizeof(scratch), bulk_end - copied);
				memcpy(scratch, src + copied, chunk);
				if (read_from_ddr)
					memcpy(dst + copied, scratch, chunk);
				else
					copy_ddr_lines(dst + copied, scratch, chunk);
				copied += chunk;
			}
		}
		else if (size >= sizeof(scratch) && other_remaining >= size
		         && disjoint_ddr_ranges(handle, src, dst, size))
		{
			// Each leg treats scratch as a CPU buffer and aligns independently to its DDR side.
			while (copied < size)
			{
				const size_t chunk = std::min(sizeof(scratch), size - copied);
				copy_ddr_bytes(handle, scratch, src + copied, chunk, true);
				copy_ddr_bytes(handle, dst + copied, scratch, chunk, false);
				copied += chunk;
			}
		}
	}

	// Finish partial lines and mapped-to-mapped copies that could not use staging.
	for (; copied < size; ++copied)
		byte_dst[copied] = byte_src[copied];
	return true;
}

// The address base can be the mapping itself or an allocation inside it.
// Check the remaining space before doing any pointer or offset addition.
static bool valid_ddr_range(const UIOHandle& handle, const struct addr& addr, uint32_t size)
{
	uint64_t remaining = ddr_mapping_remaining(handle, addr.ddr_vaddr);
	if (addr.allocation_size != 0)
		remaining = std::min(remaining, addr.allocation_size);
	return addr.offset <= remaining && size <= remaining - addr.offset;
}

int read_ddr(void* handle, struct addr addr, uint8_t* buf, uint32_t size)
{
	if (size == 0)
		return vart_ml_error::SUCCESS;

	std::shared_lock lock(uio_mutex);
	const auto*      uio_handle = static_cast<const UIOHandle*>(handle);
	if (!uio_handle || !buf || !addr.ddr_vaddr || !valid_ddr_range(*uio_handle, addr, size)
	    || !copy_ddr_bytes(
	        *uio_handle, buf, static_cast<const uint8_t*>(addr.ddr_vaddr) + addr.offset, size, true))
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "Invalid UIO read: base %p, offset %llu, size %u.\n",
		                           addr.ddr_vaddr,
		                           static_cast<unsigned long long>(addr.offset),
		                           size);
	return vart_ml_error::SUCCESS;
}

int write_ddr(void* handle, struct addr addr, const uint8_t* buf, uint32_t size)
{
	if (size == 0)
		return vart_ml_error::SUCCESS;

	std::shared_lock lock(uio_mutex);
	const auto*      uio_handle = static_cast<const UIOHandle*>(handle);
	if (!uio_handle || !buf || !addr.ddr_vaddr || !valid_ddr_range(*uio_handle, addr, size)
	    || !copy_ddr_bytes(
	        *uio_handle, static_cast<uint8_t*>(addr.ddr_vaddr) + addr.offset, buf, size, false))
		return vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_RW_FAILURE,
		                           "Invalid UIO write: base %p, offset %llu, size %u.\n",
		                           addr.ddr_vaddr,
		                           static_cast<unsigned long long>(addr.offset),
		                           size);
	return vart_ml_error::SUCCESS;
}

void read_noc(void* handle, uint64_t offset, uint32_t* buf, uint32_t wordsize)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	uint32_t* src = (uint32_t*)((uint8_t*)uio_handle->noc.base_vaddr + offset);
	for (size_t i = 0; i < wordsize; i++)
		*buf++ = *src++;
}

void write_noc(void* handle, uint64_t offset, const uint32_t* buf, uint32_t wordsize)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	uint32_t* dest = (uint32_t*)((uint8_t*)uio_handle->noc.base_vaddr + offset);
	for (size_t i = 0; i < wordsize; i++)
		*dest++ = *buf++;
}

uint64_t get_phy_addr(void* handle, void* ddr_vaddr)
{
	std::lock_guard lock(uio_mutex);
	UIOHandle*      uio_handle = (UIOHandle*)handle;

	std::map<void*, ddr_coordinates>::iterator local_ddr_itr = uio_handle->local_ddr_map.find(ddr_vaddr);

	if (local_ddr_itr == uio_handle->local_ddr_map.end())
		return 0;

	size_t   ddr_idx = local_ddr_itr->second.ddr_idx;
	uint64_t offset  = local_ddr_itr->second.offset;

	std::map<uint64_t, ddr_block>::iterator ddr_itr = uio_handle->ddr_map[ddr_idx].find(offset);

	if (ddr_itr != uio_handle->ddr_map[ddr_idx].end())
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
	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (ddrIdx < uio_handle->ddr.size())
		return (void*)uio_handle->ddr[ddrIdx].base_vaddr;

	ddrIdx -= uio_handle->ddr.size();
	if (ddrIdx >= uio_handle->memtiles.size())
		return nullptr;
	return (void*)uio_handle->memtiles[ddrIdx].base_vaddr;
}

static uint64_t get_nbuff_conf_val(void* handle, uint64_t phy_addr)
{
	if (!is_arch_set)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	if (l_arch != AIEML_V1C && l_arch != AIEML_V2A)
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

int
ddr_allocate_sub(void* handle, struct addr* parent_addr, uint64_t offset, uint64_t size, struct addr* addr)
{
	addr->ddr_vaddr      = ddr_malloc_sub(handle, parent_addr->ddr_vaddr, offset, size);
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
static uint64_t ddr_find_free_offset(UIOHandle* uio_handle, size_t ddrIdx, size_t size)
{
	const uint64_t ddr_size  = get_extmemlen(uio_handle, ddrIdx);
	uint64_t       candidate = 0;

	for (const auto& entry : uio_handle->ddr_map[ddrIdx])
	{
		// Views are covered by their parent reservation.
		if (entry.second.allocation_references == 0)
			continue;

		// Validate the recorded range before adding its offset and size.
		if (entry.first > ddr_size || entry.second.reserved_size > ddr_size - entry.first)
			return UINT64_MAX;

		if (candidate <= entry.first && size <= entry.first - candidate)
			return candidate;

		// Advance past the owning allocation.
		const uint64_t end = entry.first + entry.second.reserved_size;
		if (end > candidate)
			candidate = end;
	}

	if (candidate <= ddr_size && size <= ddr_size - candidate)
		return candidate;

	return UINT64_MAX;
}

void* ddr_malloc(void* handle, size_t ddrIdx, size_t size)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard malloc_mutex_lock(uio_mutex);

	constexpr size_t alignment = 256;
	if (size == 0 || size > std::numeric_limits<size_t>::max() - (alignment - 1))
	{
		vart_ml_log(LOG_ERR, "Invalid DDR allocation size: %zu bytes.\n", size);
		return NULL;
	}

	// Reserve the same aligned size in the gap scan and allocation record.
	const size_t aligned_size = (size + alignment - 1) & ~(alignment - 1);
	uint64_t     offset       = ddr_find_free_offset(uio_handle, ddrIdx, aligned_size);

	if (offset == UINT64_MAX)
	{
		vart_ml_log(LOG_ERR,
		            "Error: Not enough space available in DDR %zu to allocate a buffer of %zu bytes."
		            " (DDR total: %zu bytes)\n",
		            ddrIdx,
		            size,
		            (size_t)get_extmemlen(uio_handle, ddrIdx));
		return NULL;
	}

	void* vaddr = (uint8_t*)uio_handle->ddr[ddrIdx].base_vaddr + offset;

	ddr_coordinates new_coordinates;

	new_coordinates.ddr_idx           = ddrIdx;
	new_coordinates.offset            = offset;
	new_coordinates.allocation_offset = offset;
	new_coordinates.requested_size    = size;

	uio_handle->local_ddr_map[vaddr] = new_coordinates;

	ddr_block new_block;

	new_block.phy_addr              = get_extmemBaseAddr(uio_handle, ddrIdx) + offset;
	new_block.reserved_size         = aligned_size;
	new_block.pid                   = getpid();
	new_block.allocation_references = 1;

	uio_handle->ddr_map[ddrIdx][offset] = new_block;

	return vaddr;
}

void* ddr_malloc_sub(void* handle, void* parent_vaddr, size_t offset, size_t size)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard malloc_mutex_lock(uio_mutex);

	auto parent_itr = uio_handle->local_ddr_map.find(parent_vaddr);
	if (parent_itr == uio_handle->local_ddr_map.end() || parent_itr->second.references == 0)
	{
		vart_ml_log(LOG_ERR, "Parent vaddr not found in local_ddr_map.\n");
		return NULL;
	}

	const auto& parent         = parent_itr->second;
	const auto  ddr_idx        = parent.ddr_idx;
	const auto  allocation_off = parent.allocation_offset;
	auto&       blocks         = uio_handle->ddr_map[ddr_idx];
	auto        allocation_itr = blocks.find(allocation_off);
	if (allocation_itr == blocks.end() || !blocks.contains(parent.offset))
	{
		vart_ml_log(LOG_ERR, "Parent buffer not found in ddr_map.\n");
		return NULL;
	}

	const size_t parent_size = parent.requested_size;
	if (size == 0 || offset > parent_size || size > parent_size - offset)
	{
		vart_ml_log(LOG_ERR, "Sub-buffer [offset=%zu, size=%zu] overflows parent buffer.\n", offset, size);
		return NULL;
	}

	void*           sub_vaddr = (uint8_t*)parent_vaddr + offset;
	ddr_coordinates coordinates;
	coordinates.ddr_idx           = ddr_idx;
	coordinates.offset            = parent.offset + offset;
	coordinates.allocation_offset = allocation_off;
	coordinates.requested_size    = size;

	ddr_block block;
	block.phy_addr = get_extmemBaseAddr(handle, ddr_idx) + coordinates.offset;
	block.pid      = getpid();

	// Views with the same pointer share the first registered extent. Keep the
	// allocation extent when a view starts at its base so it can still create siblings.
	const auto [block_itr, inserted_block] = blocks.try_emplace(coordinates.offset, block);
	try
	{
		const auto [view_itr, inserted_view] = uio_handle->local_ddr_map.try_emplace(sub_vaddr, coordinates);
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
	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard free_mutex_lock(uio_mutex);

	auto view_itr = uio_handle->local_ddr_map.find(ddr_vaddr);
	if (view_itr == uio_handle->local_ddr_map.end() || view_itr->second.references == 0)
		return vart_ml_error::SUCCESS;

	const size_t   ddr_idx        = view_itr->second.ddr_idx;
	const uint64_t offset         = view_itr->second.offset;
	const uint64_t allocation_off = view_itr->second.allocation_offset;
	auto&          blocks         = uio_handle->ddr_map[ddr_idx];
	auto           allocation_itr = blocks.find(allocation_off);
	assert(allocation_itr != blocks.end() && allocation_itr->second.allocation_references != 0);

	--view_itr->second.references;
	--allocation_itr->second.allocation_references;
	if (offset != allocation_off && view_itr->second.references == 0)
	{
		blocks.erase(offset);
		uio_handle->local_ddr_map.erase(view_itr);
	}

	// Keep the parent reserved, even if it was freed before its views.
	if (allocation_itr->second.allocation_references == 0)
	{
		void* parent_vaddr = (uint8_t*)ddr_vaddr - (offset - allocation_off);
		uio_handle->local_ddr_map.erase(parent_vaddr);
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
	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard destroy_mutex_lock(uio_mutex);

	// Preserve the backend while runners or tensor allocations still depend on it.
	for (const auto& ip : uio_handle->ip)
		if (ip.connect_count != 0)
			return vart_ml_log_err_msg(vart_ml_error::IO_CONTEXT_IN_USE,
			                           "Cannot destroy UIO context with active IP connections.\n");

	if (!uio_handle->local_ddr_map.empty())
		return vart_ml_log_err_msg(vart_ml_error::IO_CONTEXT_IN_USE,
		                           "Cannot destroy UIO context with live buffer allocations.\n");

	int err = vart_ml_error::SUCCESS;

	const auto record_error = [&](int cleanup_err) {
		if (err == vart_ml_error::SUCCESS)
			err = cleanup_err;
	};

	for (size_t ip_idx = 0; ip_idx < uio_handle->ip.size(); ip_idx++)
		record_error(disconnect_ip_helper(uio_handle->ip[ip_idx]));

	// Free all allocated ddr blocks
	std::map<void*, ddr_coordinates>::iterator local_ddr_itr = uio_handle->local_ddr_map.begin();

	while (local_ddr_itr != uio_handle->local_ddr_map.end())
	{
		size_t   ddr_idx = local_ddr_itr->second.ddr_idx;
		uint64_t offset  = local_ddr_itr->second.offset;

		std::map<uint64_t, ddr_block>::iterator ddr_itr = uio_handle->ddr_map[ddr_idx].find(offset);

		if (ddr_itr != uio_handle->ddr_map[ddr_idx].end())
			uio_handle->ddr_map[ddr_idx].erase(ddr_itr);

		local_ddr_itr = uio_handle->local_ddr_map.erase(local_ddr_itr);
	}

	for (const auto& region : uio_handle->ddr)
		if (munmap((void*)region.base_vaddr, region.size))
			record_error(
			    vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap VART ML DDR.\n"));

	if (uio_handle->noc.size && munmap((void*)uio_handle->noc.base_vaddr, uio_handle->noc.size))
		record_error(vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap NOC.\n"));

	if (devicetree_memtiles.size && munmap((void*)devicetree_memtiles.base_vaddr, devicetree_memtiles.size))
		record_error(vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_UNMAP_FAILURE, "munmap MEMTILES.\n"));

	devicetree_memtiles = {};

	// Close peripheral descriptors and descriptors for IPs that failed to map.
	for (const auto& [name, fd] : uiofd)
		if (fd != -1 && close(fd))
			record_error(
			    vart_ml_log_err_msg(FILE_ACCESS_CLOSE_FAILURE, "Failed to close /dev/%s\n", name.c_str()));
	uiofd.clear();

	if (uio_handle)
		delete uio_handle;

	ips_name.clear();
	is_peripheral_ready = false;
	is_memtile_ready    = false;
	is_arch_set         = false;

	return err;
}

void print_fpga_info(void* handle, uint32_t ip_idx)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;
	auto&      fpga_info  = uio_handle->ip[ip_idx].fpga_info;

	if (fpga_info.empty())
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_FPGA_INFO));

	return print_fpga_info(fpga_info);
}

unsigned int get_ip_fpga_info_attribute(void* handle, uint32_t ip_idx, char* attr)
{
	UIOHandle* uio_handle = (UIOHandle*)handle;
	auto&      fpga_info  = uio_handle->ip[ip_idx].fpga_info;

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
	UIOHandle* uio_handle = (UIOHandle*)handle;
	auto&      fpga_info  = uio_handle->ip[ip_idx].fpga_info;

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

	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (extmemIdx < uio_handle->ddr.size())
		return uio_handle->ddr[extmemIdx].size;

	extmemIdx -= uio_handle->ddr.size();
	return uio_handle->memtiles[extmemIdx].size;
}

size_t get_ddr_free_bytes(void* handle, size_t ddrIdx)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	UIOHandle* uio_handle = (UIOHandle*)handle;

	std::lock_guard lock(uio_mutex);

	size_t   total      = get_extmemlen(handle, ddrIdx);
	size_t   free_bytes = 0;
	uint64_t cursor     = 0;

	for (const auto& entry : uio_handle->ddr_map[ddrIdx])
	{
		// Views are covered by their parent reservation.
		if (entry.second.allocation_references == 0)
			continue;

		if (entry.first > cursor)
			free_bytes += entry.first - cursor;
		cursor = entry.first + entry.second.reserved_size;
	}
	if (total > cursor)
		free_bytes += total - cursor;

	return free_bytes;
}

size_t get_noclen(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	return ((UIOHandle*)handle)->noc.size;
}

size_t get_nbddrs(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	return ((UIOHandle*)handle)->ddr.size();
}

size_t get_nbextmems(void* handle)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	UIOHandle* uio_handle = (UIOHandle*)handle;

	return uio_handle->ddr.size() + uio_handle->memtiles.size();
}

size_t get_extmemBaseAddr(void* handle, size_t extmemIdx)
{
	if (!is_peripheral_ready)
		throw std::runtime_error(vart_ml_error::exception_message(vart_ml_error::CONFIG_MISSING_PERIPHERALS));

	UIOHandle* uio_handle = (UIOHandle*)handle;

	if (extmemIdx < uio_handle->ddr.size())
		return (size_t)uio_handle->ddr[extmemIdx].phy_addr;

	extmemIdx -= uio_handle->ddr.size();
	return (size_t)uio_handle->memtiles[extmemIdx].phy_addr;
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
	UIOHandle* uio_handle = (UIOHandle*)handle;

	// Print top border
	printf("╔═══════════════════════════════════════════════════════════════════════════════════════╗\n");

	// Print mode title
	printf("║%-87s║\n", "                                     UIO MODE");

	// Print separator after title
	printf("╠══════════════════════╦════════════════════╦════════════════════╦══════════════════════╣\n");

	// Print table header
	printf("║ %-20s ║ %-18s ║ %-18s ║ %-20s ║\n", "NAME", "ADDRESS", "SIZE", "ATTRIBUTE");

	// Print separator
	printf("╠══════════════════════╬════════════════════╬════════════════════╬══════════════════════╣\n");

	// Print DDR resources
	for (size_t i = 0; i < uio_handle->ddr.size(); i++)
	{
		char name[32];
		snprintf(name, sizeof(name), "ddr_%zu", i);
		printf("║ %-20s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       name,
		       uio_handle->ddr[i].phy_addr,
		       uio_handle->ddr[i].size,
		       "-");
	}

	// Print memtiles resources
	for (size_t i = 0; i < uio_handle->memtiles.size(); i++)
	{
		char name[32];
		snprintf(name, sizeof(name), "memtiles_%zu", i);
		printf("║ %-20s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       name,
		       uio_handle->memtiles[i].phy_addr,
		       uio_handle->memtiles[i].size,
		       "-");
	}

	// Print NOC resource
	if (uio_handle->noc.size > 0)
	{
		printf("║ %-20s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       "noc",
		       uio_handle->noc.phy_addr,
		       uio_handle->noc.size,
		       "-");
	}

	// Print IP resources
	size_t ip_count = 0;
	size_t pp_count = 0;
	for (size_t i = 0; i < uio_handle->ip.size(); i++)
	{
		char node_name[32];
		if (uio_handle->ip[i].is_pp)
		{
			snprintf(node_name, sizeof(node_name), "pp_%zu", pp_count);
			pp_count++;
		}
		else
		{
			snprintf(node_name, sizeof(node_name), "ip_%zu", ip_count);
			ip_count++;
		}

		// Print IP/PP header
		printf("║ %-20s ║ %-18s ║ %-18s ║ %-20s ║\n", node_name, "-", "-", "-");

		// Print kernel_name
		printf("║   %-18s ║ %-18s ║ %-18s ║ %-20s ║\n",
		       "kernel_name",
		       "-",
		       "-",
		       uio_handle->ip[i].kernel_name.c_str());

		// Print timestamp
		char timestamp_str[32];
		snprintf(timestamp_str, sizeof(timestamp_str), "0x%08x", uio_handle->ip[i].timestamp);
		printf("║   %-18s ║ %-18s ║ %-18s ║ %-20s ║\n", "timestamp", "-", "-", timestamp_str);

		// Print ctrlbus
		printf("║   %-18s ║ 0x%016zx ║ 0x%016zx ║ %-20s ║\n",
		       "ctrlbus",
		       uio_handle->ip[i].ctrlbus.phy_addr,
		       uio_handle->ip[i].ctrlbus.size,
		       "-");
	}

	// Print bottom border
	printf("╚══════════════════════╩════════════════════╩════════════════════╩══════════════════════╝\n");
}
