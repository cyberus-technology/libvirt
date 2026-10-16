/*
 * Copyright Intel Corp. 2020-2021
 *
 * ch_monitor.c: Manage Cloud-Hypervisor interactions
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library.  If not, see
 * <http://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <curl/curl.h>

#include "ch_conf.h"
#include "ch_domain.h"
#include "ch_events.h"
#include "ch_interface.h"
#include "ch_monitor.h"
#include "ch_pci_addr.h"
#include "ch_socket.h"
#include "domain_interface.h"
#include "libvirt/libvirt.h"
#include "numa_conf.h"
#include "viralloc.h"
#include "vircommand.h"
#include "virerror.h"
#include "virfile.h"
#include "virjson.h"
#include "virlog.h"
#include "virpidfile.h"
#include "virprocess.h"
#include "virstring.h"

#define VIR_FROM_THIS VIR_FROM_CH

VIR_LOG_INIT("ch.ch_monitor");

VIR_ENUM_IMPL(virCHMigrationProgressOngoingPhase,
              VIR_CH_MIGRATION_PROGRESS_ONGOING_PHASE_LAST,
              "none",
              /* naming corresponds to serde JSON deserialization from Rust */
              "Starting",
              "Started",
              "MemoryFds",
              "MemoryPrecopy",
              "Completing");

VIR_ENUM_IMPL(virCHMigrationProgressState,
              VIR_CH_MIGRATION_PROGRESS_STATE_LAST,
              "invalid",
              /* naming corresponds to serde JSON deserialization from Rust */
              "Cancelled",
              "Failed",
              "Finished",
              "Ongoing");

VIR_ENUM_IMPL(virCHMigrationTransportMode,
              VIR_CH_MIGRATION_TRANSPORT_MODE_LAST,
              /* naming corresponds to serde JSON deserialization from Rust */
              "Local",
              "Tcp",);

static virClass *virCHMonitorClass;
static void virCHMonitorDispose(void *obj);
static void virCHMonitorThreadInfoFree(virCHMonitor *mon);

static int virCHMonitorOnceInit(void)
{
    if (!VIR_CLASS_NEW(virCHMonitor, virClassForObjectLockable()))
        return -1;

    return 0;
}
static int
chMonitorSocketConnect(virCHMonitor *mon);

VIR_ONCE_GLOBAL_INIT(virCHMonitor);

int virCHMonitorShutdownVMM(virCHMonitor *mon);

static int
virCHMonitorBuildCPUTopologyJson(virJSONValue *content, virDomainDef *vmdef)
{
    if (virDomainDefGetVcpusTopology(vmdef, NULL) != 0) {
        return -1;
    }
    if (virJSONValueObjectAppendNumberInt(content, "threads_per_core", vmdef->cpu->threads) < 0)
        return -1;
    if (virJSONValueObjectAppendNumberInt(content, "cores_per_die", vmdef->cpu->cores) < 0)
        return -1;
    if (virJSONValueObjectAppendNumberInt(content, "dies_per_package", vmdef->cpu->dies) < 0)
        return -1;
    if (virJSONValueObjectAppendNumberInt(content, "packages", vmdef->cpu->sockets) < 0)
        return -1;
    return 0;
}

static int
virCHMonitorBuildCPUJson(virJSONValue *content, virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) cpus = NULL;
    g_autoptr(virJSONValue) topology = virJSONValueNewObject();
    unsigned int maxvcpus = 0;
    unsigned int nvcpus = 0;
    virDomainVcpuDef *vcpu;
    size_t i;

    /* count maximum allowed number vcpus and enabled vcpus when boot.*/
    maxvcpus = virDomainDefGetVcpusMax(vmdef);
    for (i = 0; i < maxvcpus; i++) {
        vcpu = virDomainDefGetVcpu(vmdef, i);
        if (vcpu->online)
            nvcpus++;
    }

    if (maxvcpus != 0 || nvcpus != 0) {
        cpus = virJSONValueNewObject();
        if (virJSONValueObjectAppendNumberInt(cpus, "boot_vcpus", nvcpus) < 0)
            return -1;
        if (virJSONValueObjectAppendNumberInt(cpus, "max_vcpus", vmdef->maxvcpus) < 0)
            return -1;
        /* Preserve nested virtualization now that CH defaults it to off. */
        if (virJSONValueObjectAppendBoolean(cpus, "nested", true) < 0)
            return -1;
        if (virCHMonitorBuildCPUTopologyJson(topology, vmdef) == 0) {
            DBG("Using CPU topology: %d:%d:%d:%d", vmdef->cpu->sockets, vmdef->cpu->dies, vmdef->cpu->cores, vmdef->cpu->threads);
            if (virJSONValueObjectAppend(cpus, "topology", &topology) < 0)
                return -1;
        }
        if (vmdef->features[VIR_DOMAIN_FEATURE_HYPERV] == VIR_DOMAIN_HYPERV_MODE_CUSTOM) {
            DBG("Enable HyperV CPU enlightenments");
            if (virJSONValueObjectAppendBoolean(cpus, "kvm_hyperv", true) < 0)
                return -1;
        }
        if (vmdef->cpu && vmdef->cpu->mode == VIR_CPU_MODE_CUSTOM && vmdef->cpu->model) {
            DBG("Use custom CPU model: %s", vmdef->cpu->model);
            if (virJSONValueObjectAppendString(cpus, "profile", vmdef->cpu->model) < 0)
                return -1;
        }
        if (virJSONValueObjectAppend(content, "cpus", &cpus) < 0)
            return -1;
    }

    return 0;
}

/**
 * CHV example NUMA cmdline:
 *--numa guest_numa_id=0,cpus=[0,1],memory_zones=[fast_mem] \
  --numa guest_numa_id=1,cpus=[2,3],memory_zones=[bulk_mem] \
  --memory-zone id=fast_mem,size=2G,host_numa_node=0,hugepages=on,hugepage_size=1G,prefault=on \
  --memory-zone id=bulk_mem,size=6G,host_numa_node=1,hugepages=on,hugepage_size=2M \
 */
static int
virCHMonitorBuildNumaJson(virJSONValue *content, virDomainDef *def)
{
    size_t ncells = virDomainNumaGetNodeCount(def->numa);
    size_t i = 0;
    size_t j = 0;
    virBitmap *cpus = NULL;
    g_auto(virBuffer) buf = VIR_BUFFER_INITIALIZER;
    g_autoptr(virJSONValue) numas = virJSONValueNewArray();

    if (ncells == 0) {
        return 0;
    }

    for (i = 0; i < ncells; i++) {
        ssize_t lastcpu = 0;
        g_autoptr(virJSONValue) numa = virJSONValueNewObject();
        g_autoptr(virJSONValue) mem_zones = virJSONValueNewArray();
        char *mem_zone_str = g_strdup_printf("zone%lu", i);
        g_autoptr(virJSONValue) mem_zone_id = virJSONValueNewString(mem_zone_str);
        g_autoptr(virJSONValue) cpu_arr = virJSONValueNewArray();

        cpus = virDomainNumaGetNodeCpumask(def->numa, i);
        lastcpu = virBitmapLastSetBit(cpus);

        // Go through bitmap and check set bits which correspond to CPUs
        // We create an array of vCPU IDs: [1,2,3] of CPUs belonging to the
        // respective NUMA node.
        for (j = 0; j < lastcpu + 1; j++) {
            if (virBitmapIsBitSet(cpus, j)) {
                g_autoptr(virJSONValue) cpu_id = virJSONValueNewNumberUint(j);
                if (virJSONValueArrayAppend(cpu_arr, &cpu_id) < 0)
                    return -1;
            }

        }

        if (virJSONValueObjectAppendNumberUlong(numa, "guest_numa_id", i) < 0)
            return -1;

        if (virJSONValueArrayAppend(mem_zones, &mem_zone_id) < 0)
            return -1;

        if (virJSONValueObjectAppend(numa, "memory_zones", &mem_zones) < 0)
            return -1;

        if (virJSONValueObjectAppend(numa, "cpus", &cpu_arr) < 0)
            return -1;

        if (virJSONValueArrayAppend(numas, &numa) < 0)
            return -1;
    }

    if (virJSONValueObjectAppend(content, "numa", &numas) < 0)
        return -1;
    return 0;
}

static int
virCHMonitorBuildConsoleJson(virJSONValue *content,
                             virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) console = virJSONValueNewObject();
    g_autoptr(virJSONValue) serial = virJSONValueNewObject();

    if (vmdef->nconsoles) {
        if (vmdef->consoles[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY) {
            DBG("Create Serial with type: %d", vmdef->consoles[0]->info.type);
            if (virJSONValueObjectAppendString(console, "mode", "Pty") < 0)
                return -1;
        }
    } else {
        DBG("Disable default virtio console device in CHV");
        if (virJSONValueObjectAppendString(console, "mode", "Off") < 0)
            return -1;
    }
    if (virJSONValueObjectAppend(content, "console", &console) < 0)
        return -1;

    if (vmdef->nserials) {
        if (vmdef->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY) {
            if (virJSONValueObjectAppendString(serial, "mode", "Pty") < 0)
                return -1;
        } else if (vmdef->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_UNIX) {
            if (virJSONValueObjectAppendString(serial, "mode", "Socket") < 0)
                return -1;
            if (virJSONValueObjectAppendString(serial,
                                               "socket",
                                               vmdef->serials[0]->source->data.file.path) < 0)
                return -1;
        } else if (vmdef->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_FILE) {
            if (virJSONValueObjectAppendString(serial, "mode", "File") < 0)
                return -1;
            if (virJSONValueObjectAppendString(serial,
                                               "file",
                                               vmdef->serials[0]->source->data.file.path) < 0)
                return -1;
        } else if (vmdef->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_TCP) {
            g_autofree char *url = g_strdup_printf("%s:%s",
                                                   vmdef->serials[0]->source->data.tcp.host,
                                                   vmdef->serials[0]->source->data.tcp.service);
            if (virJSONValueObjectAppendString(serial, "mode", "Tcp") < 0)
                return -1;
            if (virJSONValueObjectAppendString(serial, "url", url) < 0)
                return -1;
            if (vmdef->serials[0]->source->logfile) {
                if (virJSONValueObjectAppendString(serial,
                                                   "file",
                                                   vmdef->serials[0]->source->logfile) < 0)
                    return -1;
            }
        }

        if (virJSONValueObjectAppend(content, "serial", &serial) < 0)
            return -1;
    }

    return 0;
}

static int
virCHMonitorBuildPayloadJson(virJSONValue *content, virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) payload = virJSONValueNewObject();

    if (vmdef->os.kernel == NULL) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("Kernel image path is not defined. With sev_snp=on, pass an igvm path"));
        return -1;
    }

    if (vmdef->sec &&
        vmdef->sec->sectype == VIR_DOMAIN_LAUNCH_SECURITY_SEV_SNP) {
        if (virJSONValueObjectAppendString(payload, "igvm", vmdef->os.kernel) < 0)
            return -1;

        if (vmdef->sec->data.sev_snp.host_data) {
            size_t len;
            const size_t host_data_len = 32;
            g_autofree unsigned char *buf = NULL;
            g_autofree char *host_data = NULL;

            /* Libvirt provided host_data is base64 encoded and cloud-hypervisor
               requires host_data as hex encoded. Base64 decode and hex encode
               before sending to cloud-hypervisor.*/
            buf = g_base64_decode(vmdef->sec->data.sev_snp.host_data, &len);
            if (len != host_data_len) {
                virReportError(VIR_ERR_CONFIG_UNSUPPORTED,
                               _("Invalid host_data provided. Expected '%1$zu' bytes"),
                               host_data_len);
                return -1;
            }

            host_data = virStringFormatHex(buf, host_data_len);
            if (virJSONValueObjectAppendString(payload, "host_data",
                                               host_data) < 0)
                return -1;
        }
    } else {
        if (virJSONValueObjectAdd(&payload,
                                  "s:kernel", vmdef->os.kernel,
                                  "S:cmdline", vmdef->os.cmdline,
                                  "S:initramfs", vmdef->os.initrd,
                                  NULL) < 0)
            return -1;
    }

    if (virJSONValueObjectAppend(content, "payload", &payload) < 0)
        return -1;

    return 0;
}

static int
virCHMonitorBuildKernelRelatedJson(virJSONValue *content, virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) kernel = virJSONValueNewObject();
    g_autoptr(virJSONValue) cmdline = virJSONValueNewObject();
    g_autoptr(virJSONValue) initramfs = virJSONValueNewObject();

    if (vmdef->os.kernel == NULL) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Kernel image path in this domain is not defined"));
        return -1;
    } else {
        if (virJSONValueObjectAppendString(kernel, "path", vmdef->os.kernel) < 0)
            return -1;
        if (virJSONValueObjectAppend(content, "kernel", &kernel) < 0)
            return -1;
    }

    if (vmdef->os.cmdline) {
        if (virJSONValueObjectAppendString(cmdline, "args", vmdef->os.cmdline) < 0)
            return -1;
        if (virJSONValueObjectAppend(content, "cmdline", &cmdline) < 0)
            return -1;
    }

    if (vmdef->os.initrd != NULL) {
        if (virJSONValueObjectAppendString(initramfs, "path", vmdef->os.initrd) < 0)
            return -1;
        if (virJSONValueObjectAppend(content, "initramfs", &initramfs) < 0)
            return -1;
    }

    return 0;
}

static void virCHMonitorBuildHugePageJson(virJSONValue *content, size_t size)
{
    DBG("hugepage: size=%ld", size);

    virJSONValueObjectAppendBoolean(content, "hugepages", true);
    virJSONValueObjectAppendNumberInt(content, "hugepage_size", size);
}

static int
virCHMonitorBuildPrefaultJson(virJSONValue *content, virDomainDef *def)
{
    if (def->mem.allocation == VIR_DOMAIN_MEMORY_ALLOCATION_IMMEDIATE) {
        DBG("memory: prefaulting has been requested");
        if (virJSONValueObjectAppendBoolean(content, "prefault", true) < 0)
            return -1;
    }

    return 0;
}

/**
 * CHV example NUMA cmdline:
 *--numa guest_numa_id=0,cpus=[0,1],memory_zones=[fast_mem] \
  --numa guest_numa_id=1,cpus=[2,3],memory_zones=[bulk_mem] \
  --memory-zone id=fast_mem,size=2G,host_numa_node=0,hugepages=on,hugepage_size=1G,prefault=on \
  --memory-zone id=bulk_mem,size=6G,host_numa_node=1,hugepages=on,hugepage_size=2M \

  In this function we only define the memory zones
 */
int
virCHMonitorBuildMemoryZonesJson(virJSONValue *content, virDomainDef *def)
{
    size_t ncells = virDomainNumaGetNodeCount(def->numa);
    size_t i = 0;
    g_autoptr(virJSONValue) zones = virJSONValueNewArray();

    DBG("Found NUMA cell configuration. Creating %ld NUMA nodes for guest VM.", ncells);

    for (i = 0; i < ncells; i++) {
        g_autofree char *id = g_strdup_printf("zone%zu", i);
        // Memory returned is in KiB, so we multiply by 1024
        unsigned long long memsize = virDomainNumaGetNodeMemorySize(def->numa, i) * 1024;
        g_autoptr(virJSONValue) zone = virJSONValueNewObject();
        virBitmap *nodes = virDomainNumatuneGetNodeset(def->numa, NULL, i);
        g_autofree char *nodeset = virBitmapFormat(nodes);
        size_t hostNodeCount = virBitmapCountBits(nodes);
        size_t hostNode = virBitmapLastSetBit(nodes);

        if (hostNodeCount > 1) {
            DBG("There are %ld host nodes specified but Cloud Hypervisor only supports 1", hostNodeCount);
            DBG("The host node mapping is dropped.");
        }

        if (virJSONValueObjectAppendString(zone, "id", id) < 0)
            return -1;

        if (virJSONValueObjectAppendNumberUlong(zone, "size", memsize) < 0)
            return -1;

        if (hostNodeCount == 1) {
            DBG("Associating guest node %lu with host node %s", i , nodeset);

            if (virJSONValueObjectAppendNumberUlong(zone, "host_numa_node", hostNode) < 0)
                return -1;
        }

        if (def->mem.nhugepages) {
            DBG("hugepage: found %ld definitions", def->mem.nhugepages);
            for (unsigned j=0; j<def->mem.nhugepages; ++j) {
                size_t size = def->mem.hugepages[j].size * 1024;

                if (def->mem.hugepages[j].nodemask) {
                    if (virBitmapIsBitSet(def->mem.hugepages[j].nodemask, i)) {
                        virCHMonitorBuildHugePageJson(zone, size);
                        break;
                    }
                } else {
                    DBG("hugepage: applying default definition");
                    virCHMonitorBuildHugePageJson(zone, size);
                }
            }
        }

        if (virCHMonitorBuildPrefaultJson(zone, def) < 0)
            return -1;

        if (virJSONValueArrayAppend(zones, &zone) < 0)
            return -1;
    }
    if (virJSONValueObjectAppend(content, "zones", &zones) < 0)
        return -1;

    return 0;
}

static int
virCHMonitorBuildMemoryJson(virJSONValue *content, virDomainDef *vmdef)
{
    unsigned long long total_memory = virDomainDefGetMemoryInitial(vmdef) * 1024;
    size_t ncells = virDomainNumaGetNodeCount(vmdef->numa);

    if (total_memory != 0) {
        g_autoptr(virJSONValue) memory = virJSONValueNewObject();

        // If we have multiple NUMA nodes, then we define memory zones. When
        // memory zones are defined, the "size" field in the CHV memory config
        // must be 0
        if (ncells >= 1) {
            if (virCHMonitorBuildMemoryZonesJson(memory, vmdef) < 0) {
                return -1;
            }
            if (virJSONValueObjectAppendNumberUlong(memory, "size", 0) < 0) {
                return -1;
            }
        } else {
            if (virJSONValueObjectAppendNumberUlong(memory, "size", total_memory) < 0)
                return -1;
            if (vmdef->mem.nhugepages) {
                size_t size = vmdef->mem.hugepages[0].size * 1024;
                virCHMonitorBuildHugePageJson(memory, size);
            }
        }

        if (virCHMonitorBuildPrefaultJson(memory, vmdef) < 0)
            return -1;

        if (virJSONValueObjectAppend(content, "memory", &memory) < 0)
            return -1;
    }

    return 0;
}

static bool
virCHDiskCacheToDirectFlag(virDomainDiskDef *diskdef) {
    switch (diskdef->cachemode) {
        /* Closest equivalent */
        case VIR_DOMAIN_DISK_CACHE_DISABLE:
        case VIR_DOMAIN_DISK_CACHE_DIRECTSYNC:
            return true;
        case VIR_DOMAIN_DISK_CACHE_DEFAULT:
        case VIR_DOMAIN_DISK_CACHE_WRITETHRU:
        case VIR_DOMAIN_DISK_CACHE_WRITEBACK:
        case VIR_DOMAIN_DISK_CACHE_UNSAFE:
        case VIR_DOMAIN_DISK_CACHE_LAST:
        default:
            return false;
    }
}

int
virCHMonitorBuildDiskJson(virJSONValue *disks, virDomainDiskDef *diskdef)
{
    g_autoptr(virJSONValue) disk = virJSONValueNewObject();

    if (!diskdef->src)
        return -1;

    if (!disk) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "Failed to allocate memory for disk JSON!");
        return -1;
    }

    switch (diskdef->src->type) {
    case VIR_STORAGE_TYPE_FILE:
        if (!diskdef->src->path) {
            virReportError(VIR_ERR_INVALID_ARG, "%s",
                           _("Missing disk file path in domain"));
            return -1;
        }
        if (diskdef->bus != VIR_DOMAIN_DISK_BUS_VIRTIO) {
            virReportError(VIR_ERR_INVALID_ARG,
                           _("Only virtio bus types are supported for '%1$s'"),
                           diskdef->src->path);
            return -1;
        }
        if (virJSONValueObjectAppendString(disk, "id", diskdef->info.alias) < 0)
            return -1;
        if (virJSONValueObjectAppendString(disk, "path", diskdef->src->path) < 0)
            return -1;

        if (diskdef->serial) {
            char serial_buf[VIRTIO_BLK_ID_BYTES + 1];
            memset(serial_buf, 0, VIRTIO_BLK_ID_BYTES + 1);
            strncpy(&serial_buf[0], diskdef->serial, VIRTIO_BLK_ID_BYTES);
            if (virJSONValueObjectAppendString(disk, "serial", serial_buf) < 0)
                return -1;
        }

        if (diskdef->src->readonly) {
            if (virJSONValueObjectAppendBoolean(disk, "readonly", true) < 0)
                return -1;
        }
        if (virJSONValueObjectAppendBoolean(disk, "direct", virCHDiskCacheToDirectFlag(diskdef)) < 0)
            return -1;
        if (diskdef->queues > 1) {
            if (virJSONValueObjectAppendNumberInt(disk, "num_queues",
                                                  diskdef->queues) < 0)
                return -1;
        }
        if (diskdef->queue_size) {
            /* Power of 2 check: (n & n - 1)) == 0 */
            if ((diskdef->queue_size & (diskdef->queue_size - 1)) != 0) {
                virReportError(
                    VIR_ERR_INTERNAL_ERROR,
                    ("queue_size (%d) is not a power of 2"),
                    diskdef->queue_size
                );
            }
            if (virJSONValueObjectAppendNumberUint(disk, "queue_size",
                                                   diskdef->queue_size) < 0)
                return -1;
        }

        if (diskdef->info.type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
            if (virJSONValueObjectAppendNumberInt(disk, "pci_device_id", diskdef->info.addr.pci.slot) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR,
                           ("Failed to add slot number to JSON for disk with alias '%s'"),
                           diskdef->info.alias);
                return -1;
            }
        }

        if (diskdef->info.bootIndex) {
            // CHV can only generate Open Firmware device paths for devices connected to PCI bus 0
            // in domain 0. See CHV code for details.
            if ((diskdef->info.type != VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) || (diskdef->info.addr.pci.domain != 0) || (diskdef->info.addr.pci.bus != 0)) {
                virReportError(VIR_ERR_INVALID_ARG,
                           _("Device '%s' must be connected to PCI bus 0 in domain 0 if using bootindex"),
                           diskdef->info.alias);
                return -1;
            }
            if (virJSONValueObjectAppendNumberUint(disk, "bootindex", diskdef->info.bootIndex) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR,
                           ("Failed to add boot index to JSON for disk with alias '%s'"),
                           diskdef->info.alias);
                return -1;
            }
        }

        if (diskdef->src->format == VIR_STORAGE_FILE_RAW) {
            if (virJSONValueObjectAppendString(disk, "image_type", "Raw") < 0)
                return -1;
        }

        if (diskdef->src->format == VIR_STORAGE_FILE_QCOW2) {
            if (virJSONValueObjectAppendString(disk, "image_type", "Qcow2") < 0)
                return -1;
        }

        // By default, Cloud Hypervisor sets sparse=true for all images types.
        // We set it to false in here to prevent overcommitting of storage backends.
        if (virJSONValueObjectAppendBoolean(disk, "sparse", false) < 0)
          return -1;

        if (virJSONValueArrayAppend(disks, &disk) < 0)
            return -1;

        break;
    case VIR_STORAGE_TYPE_NONE:
    case VIR_STORAGE_TYPE_BLOCK:
    case VIR_STORAGE_TYPE_DIR:
    case VIR_STORAGE_TYPE_NETWORK:
    case VIR_STORAGE_TYPE_VOLUME:
    case VIR_STORAGE_TYPE_NVME:
    case VIR_STORAGE_TYPE_VHOST_USER:
    case VIR_STORAGE_TYPE_VHOST_VDPA:
    case VIR_STORAGE_TYPE_CTL:
    case VIR_STORAGE_TYPE_LAST:
    default:
        virReportEnumRangeError(virStorageType, diskdef->src->type);
        return -1;
    }

    return 0;
}

static int
virCHMonitorBuildDisksJson(virJSONValue *content, virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) disks = NULL;
    size_t i;

    if (vmdef->ndisks > 0) {
        disks = virJSONValueNewArray();

        for (i = 0; i < vmdef->ndisks; i++) {
            if (virCHMonitorBuildDiskJson(disks, vmdef->disks[i]) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR,
                           _("Failed to attach disk with alias '%s'"),
                           vmdef->disks[i]->info.alias);
                return -1;
            }
        }
        if (virJSONValueObjectAppend(content, "disks", &disks) < 0)
            return -1;
    }

    return 0;
}

static int
virCHMonitorBuildRngJson(virJSONValue *content, virDomainDef *vmdef)
{
    g_autoptr(virJSONValue) rng = virJSONValueNewObject();

    if (vmdef->nrngs == 0) {
        return 0;
    }

    if (vmdef->rngs[0]->model != VIR_DOMAIN_RNG_MODEL_VIRTIO) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("Only virtio model is supported for RNG devices"));
        return -1;
    }

    switch (vmdef->rngs[0]->backend) {
    case VIR_DOMAIN_RNG_BACKEND_RANDOM:
        if (virJSONValueObjectAppendString(rng, "src", vmdef->rngs[0]->source.file) < 0)
            return -1;

        // We already know that we have a VIRTIO device from above
        if (vmdef->rngs[0]->info.type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
            if (virJSONValueObjectAppendNumberInt(rng, "pci_device_id", vmdef->rngs[0]->info.addr.pci.slot) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR,
                            ("Failed to add slot number to JSON for RNG device with alias '%s'"),
                            vmdef->rngs[0]->info.alias);
                return -1;
            }
        }

        if (virJSONValueObjectAppend(content, "rng", &rng) < 0)
            return -1;

        break;

    case VIR_DOMAIN_RNG_BACKEND_EGD:
    case VIR_DOMAIN_RNG_BACKEND_BUILTIN:
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("Only RANDOM backend is supported for RNG devices"));
        return -1;

    case VIR_DOMAIN_RNG_BACKEND_LAST:
        break;
    }

    return 0;
}

/**
 * virCHMonitorBuildNetJson:
 * @net: pointer to a guest network definition
 * @jsonstr: returned network json
 *
 * Build net json to send to CH
 * Returns 0 on success or -1 in case of error
 */
int
virCHMonitorBuildNetJson(virDomainNetDef *net,
                         char **jsonstr)
{
    char macaddr[VIR_MAC_STRING_BUFLEN];
    g_autoptr(virJSONValue) net_json = virJSONValueNewObject();
    virDomainNetType actualType = virDomainNetGetActualType(net);

    if (virJSONValueObjectAppendString(net_json, "id", net->info.alias) < 0)
        return -1;

    if (actualType == VIR_DOMAIN_NET_TYPE_ETHERNET &&
        net->guestIP.nips == 1) {
        const virNetDevIPAddr *ip;
        g_autofree char *addr = NULL;
        virSocketAddr netmask;
        g_autofree char *netmaskStr = NULL;
        ip = net->guestIP.ips[0];

        if (!(addr = virSocketAddrFormat(&ip->address)))
            return -1;

        if (virJSONValueObjectAppendString(net_json, "ip", addr) < 0)
            return -1;

        if (virSocketAddrPrefixToNetmask(ip->prefix, &netmask, AF_INET) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR,
                           _("Failed to translate net prefix %1$d to netmask"),
                           ip->prefix);
            return -1;
        }

        if (!(netmaskStr = virSocketAddrFormat(&netmask)))
            return -1;

        if (virJSONValueObjectAppendString(net_json, "mask", netmaskStr) < 0)
            return -1;
    }

    if (virJSONValueObjectAppendString(net_json, "mac",
                                       virMacAddrFormat(&net->mac, macaddr)) < 0)
        return -1;

    // Cloud-Hypervisor disables network offload by default.
    if (virJSONValueObjectAppendBoolean(net_json, "offload_csum", true) < 0 ||
        virJSONValueObjectAppendBoolean(net_json, "offload_tso", true) < 0 ||
        virJSONValueObjectAppendBoolean(net_json, "offload_ufo", true) < 0)
        return -1;

    if (net->virtio != NULL) {
        if (net->virtio->iommu == VIR_TRISTATE_SWITCH_ON) {
            if (virJSONValueObjectAppendBoolean(net_json, "iommu", true) < 0)
                return -1;
        }
    }

    /* Cloud-Hypervisor expects number of queues. 1 for rx and 1 for tx.
     * Multiply queue pairs by 2 to provide total number of queues to CH
     */
    if (net->driver.virtio.queues) {
        if (virJSONValueObjectAppendNumberInt(net_json, "num_queues",
                                              2 * net->driver.virtio.queues) < 0)
            return -1;
    }

    if (net->driver.virtio.rx_queue_size || net->driver.virtio.tx_queue_size) {
        if (net->driver.virtio.rx_queue_size !=
            net->driver.virtio.tx_queue_size) {
            virReportError(VIR_ERR_CONFIG_UNSUPPORTED,
                           _("virtio rx_queue_size option %1$d is not same with tx_queue_size %2$d"),
                           net->driver.virtio.rx_queue_size,
                           net->driver.virtio.tx_queue_size);
            return -1;
        }
        if (virJSONValueObjectAppendNumberInt(net_json, "queue_size",
                                              net->driver.virtio.rx_queue_size) < 0)
            return -1;
    }

    if (net->mtu) {
        if (virJSONValueObjectAppendNumberInt(net_json, "mtu", net->mtu) < 0)
            return -1;
    }

    if (net->info.type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
        if (virJSONValueObjectAppendNumberInt(net_json, "pci_device_id", net->info.addr.pci.slot) < 0)
            return -1;
    }

    if (!(*jsonstr = virJSONValueToString(net_json, false)))
        return -1;

    return 0;
}

static int
virCHMonitorBuildDeviceJson(virJSONValue *devices,
                            virDomainHostdevDef *hostdevdef)
{
    g_autoptr(virJSONValue) device = NULL;


    if (hostdevdef->mode == VIR_DOMAIN_HOSTDEV_MODE_SUBSYS &&
        hostdevdef->source.subsys.type == VIR_DOMAIN_HOSTDEV_SUBSYS_TYPE_PCI) {
        g_autofree char *name = NULL;
        g_autofree char *path = NULL;
        virDomainHostdevSubsysPCI *pcisrc = &hostdevdef->source.subsys.u.pci;

        device = virJSONValueNewObject();
        name = virPCIDeviceAddressAsString(&pcisrc->addr);
        path = g_strdup_printf("/sys/bus/pci/devices/%s/", name);
        if (!virFileExists(path)) {
            virReportError(VIR_ERR_DEVICE_MISSING,
                           _("host pci device %1$s not found"), path);
            return -1;
        }
        if (virJSONValueObjectAppendString(device, "path", path) < 0)
            return -1;
        if (virJSONValueArrayAppend(devices, &device) < 0)
            return -1;
    }

    return 0;
}

static int
virCHMonitorBuildDevicesJson(virJSONValue *content,
                             virDomainDef *vmdef)
{
    size_t i;

    g_autoptr(virJSONValue) devices = NULL;

    if (vmdef->nhostdevs == 0)
        return 0;

    devices = virJSONValueNewArray();
    for (i = 0; i < vmdef->nhostdevs; i++) {
        if (virCHMonitorBuildDeviceJson(devices, vmdef->hostdevs[i]) < 0)
            return -1;
    }
    if (virJSONValueObjectAppend(content, "devices", &devices) < 0)
        return -1;

    return 0;
}

static int
virCHMonitorEnsurePlatform(virJSONValue **platform)
{
    if (!*platform)
        *platform = virJSONValueNewObject();

    return *platform ? 0 : -1;
}

static virSysinfoDef *
virCHMonitorFindDomainSysinfo(virDomainDef *vmdef)
{
    size_t i;

    for (i = 0; i < vmdef->nsysinfo; i++) {
        if (vmdef->sysinfo[i]->type == VIR_SYSINFO_SMBIOS)
            return vmdef->sysinfo[i];
    }

    return NULL;
}

static int
virCHMonitorBuildPlatformJson(virCHDriver *driver,
                              virJSONValue *content,
                              virDomainDef *vmdef)
{
    size_t i;
    virSysinfoDef *sysinfo = NULL;
    virSysinfoDef *domainSysinfo = virCHMonitorFindDomainSysinfo(vmdef);
    g_autoptr(virJSONValue) platform = NULL;
    const bool sevSnpEnabled = vmdef->sec &&
                               vmdef->sec->sectype == VIR_DOMAIN_LAUNCH_SECURITY_SEV_SNP;

    if (vmdef->os.smbios_mode == VIR_DOMAIN_SMBIOS_NONE ||
        vmdef->os.smbios_mode == VIR_DOMAIN_SMBIOS_EMULATE)
        return 0;

    switch (vmdef->os.smbios_mode) {
    case VIR_DOMAIN_SMBIOS_HOST:
        if (!driver->hostsysinfo) {
            virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                           _("Host SMBIOS information is not available"));
            return -1;
        }
        sysinfo = driver->hostsysinfo;
        break;

    case VIR_DOMAIN_SMBIOS_SYSINFO:
        sysinfo = domainSysinfo;
        if (!sysinfo) {
            virReportError(VIR_ERR_XML_ERROR,
                           _("Domain '%1$s' sysinfo are not available"),
                           vmdef->name);
            return -1;
        }
        break;

    default:
        break;
    }

    if (sevSnpEnabled) {
        if (virCHMonitorEnsurePlatform(&platform) < 0)
            return -1;

        if (virJSONValueObjectAppendBoolean(platform, "sev_snp", 1) < 0)
            return -1;
    }

    if (sysinfo) {
        if (virCHMonitorEnsurePlatform(&platform) < 0)
            return -1;

        if (sysinfo->system) {
            if (sysinfo->system->manufacturer &&
                virJSONValueObjectAppendString(platform, "system_manufacturer",
                                               sysinfo->system->manufacturer) < 0)
                return -1;

            if (sysinfo->system->product &&
                virJSONValueObjectAppendString(platform, "system_product_name",
                                               sysinfo->system->product) < 0)
                return -1;

            if (sysinfo->system->version &&
                virJSONValueObjectAppendString(platform, "system_version",
                                               sysinfo->system->version) < 0)
                return -1;

            if (sysinfo->system->serial &&
                virJSONValueObjectAppendString(platform, "system_serial_number",
                                               sysinfo->system->serial) < 0)
                return -1;

            if (vmdef->os.smbios_mode != VIR_DOMAIN_SMBIOS_HOST &&
                sysinfo->system->uuid &&
                virJSONValueObjectAppendString(platform, "system_uuid",
                                               sysinfo->system->uuid) < 0)
                return -1;

            if (sysinfo->system->sku &&
                virJSONValueObjectAppendString(platform, "system_sku_number",
                                           sysinfo->system->sku) < 0)
                return -1;

            if (sysinfo->system->family &&
                virJSONValueObjectAppendString(platform, "system_family",
                                               sysinfo->system->family) < 0)
                return -1;
        }

        if (sysinfo->chassis && sysinfo->chassis->asset &&
            virJSONValueObjectAppendString(platform, "chassis_asset_tag",
                                           sysinfo->chassis->asset) < 0)
            return -1;

        if (sysinfo->oemStrings && sysinfo->oemStrings->nvalues > 0) {
            g_autoptr(virJSONValue) oem_strings = virJSONValueNewArray();

            for (i = 0; i < sysinfo->oemStrings->nvalues; i++) {
                if (virJSONValueArrayAppendString(oem_strings,
                                                  sysinfo->oemStrings->values[i]) < 0)
                    return -1;
            }

            if (virJSONValueObjectAppend(platform, "oem_strings",
                                         &oem_strings) < 0)
                return -1;
        }
    }

    if (platform &&
        virJSONValueObjectAppend(content, "platform", &platform) < 0)
        return -1;

    return 0;
}

static int
virCHMonitorBuildVMJson(virCHDriver *driver, virDomainDef *vmdef,
                        char **jsonstr)
{
    g_autoptr(virJSONValue) content = virJSONValueNewObject();

    if (vmdef == NULL) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("VM is not defined"));
        return -1;
    }

    if (virCHMonitorBuildConsoleJson(content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildCPUJson(content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildMemoryJson(content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildNumaJson(content, vmdef) < 0) {
        DBG("Failed building NUMA json");
        return -1;
    }

    if (virBitmapIsBitSet(driver->chCaps, CH_KERNEL_API_DEPRCATED)) {
        if (virCHMonitorBuildPayloadJson(content, vmdef) < 0)
            return -1;
    } else if (virCHMonitorBuildKernelRelatedJson(content, vmdef) < 0) {
            return -1;
    }

    if (virCHMonitorBuildPlatformJson(driver, content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildDisksJson(content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildRngJson(content, vmdef) < 0)
        return -1;

    if (virCHMonitorBuildDevicesJson(content, vmdef) < 0)
        return -1;

    if (!(*jsonstr = virJSONValueToString(content, false)))
        return -1;

    DBG("Build VM JSON: \n %s \n", *jsonstr);
    return 0;
}

static int
virCHMonitorBuildKeyValueStringJson(char **jsonstr,
                                    const char *key,
                                    const char *value)
{
    g_autoptr(virJSONValue) content = virJSONValueNewObject();

    if (virJSONValueObjectAppendString(content, key, value) < 0)
        return -1;

    if (!(*jsonstr = virJSONValueToString(content, false)))
        return -1;

    return 0;
}

static int
chMonitorCreateSocket(const char *socket_path)
{
    struct sockaddr_un addr = { 0 };
    socklen_t addrlen = sizeof(addr);
    int fd;

    if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) {
        virReportSystemError(errno, "%s",
                             _("Unable to create UNIX socket"));
        goto error;
    }

    addr.sun_family = AF_UNIX;
    if (virStrcpyStatic(addr.sun_path, socket_path) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("UNIX socket path '%1$s' too long"),
                       socket_path);
        goto error;
    }

    if (unlink(socket_path) < 0 && errno != ENOENT) {
        virReportSystemError(errno,
                             _("Unable to unlink %1$s"),
                             socket_path);
        goto error;
    }

    if (bind(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        virReportSystemError(errno,
                             _("Unable to bind to UNIX socket path '%1$s'"),
                             socket_path);
        goto error;
    }

    if (listen(fd, 1) < 0) {
        virReportSystemError(errno,
                             _("Unable to listen to UNIX socket path '%1$s'"),
                             socket_path);
        goto error;
    }

    /* We run cloud-hypervisor with umask 0002. Compensate for the umask
     * libvirtd might be running under to get the same permission
     * cloud-hypervisor would have. */
    if (virFileUpdatePerm(socket_path, 0002, 0664) < 0)
        goto error;

    return fd;

 error:
    VIR_FORCE_CLOSE(fd);
    return -1;
}

virCHMonitor *
virCHMonitorReattach(virDomainObj *vm, virCHDriverConfig *cfg, virCHDriver *driver)
{
    // virCHDomainObjPrivate *priv = vm->privateData;
    g_autoptr(virCHMonitor) mon = NULL;
    g_autoptr(virCommand) cmd = NULL;
    VIR_AUTOCLOSE socket_fd = -1;
    int event_monitor_fd = 0;

    if (virCHMonitorInitialize() < 0)
        return NULL;

    if (!(mon = virObjectLockableNew(virCHMonitorClass)))
        return NULL;

    VIR_WITH_OBJECT_LOCK_GUARD(mon) {
        /* avoid VIR_FORCE_CLOSE()-ing garbage fd value in virCHMonitorClose */
        mon->eventmonitorfd = -1;

        if (!vm->def) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("VM is not defined"));
            return NULL;
        }

        /* prepare to launch Cloud-Hypervisor socket */
        mon->socketpath = g_strdup_printf("%s/%s-socket", cfg->stateDir, vm->def->name);

        /* Event monitor file to listen for VM state changes */
        mon->eventmonitorpath = g_strdup_printf("%s/%s-event-monitor-fifo",
                                                cfg->stateDir, vm->def->name);


        socket_fd = chMonitorSocketConnect(mon);
        if (socket_fd < 0) {
            virReportSystemError(errno,
                                 _("Cannot create socket '%1$s'"),
                                 mon->socketpath);
            return NULL;
        }

        // if ((rv = virPidFileReadPath(priv->pidfile, &vm->pid)) < 0) {
        //     virReportSystemError(-rv,
        //                          _("Domain %1$s didn't show up"),
        //                          vm->def->name);
        //     return NULL;
        // }
        // VIR_DEBUG("CH vm=%p name=%s running with pid=%lld",
        //           vm, vm->def->name, (long long)vm->pid);

        /* open the reader end of fifo before start Event Handler */
        while ((event_monitor_fd = open(mon->eventmonitorpath, O_RDONLY)) < 0) {
            if (errno == EINTR) {
                /* 100 milli seconds */
                g_usleep(100000);
                continue;
            }
            /* Any other error should be a BUG(kernel/libc/libvirtd)
             * (ENOMEM can happen on exceeding per-user limits)
             */
            VIR_ERROR(_("%1$s: Failed to open the event monitor FIFO(%2$s) read end!"),
                      vm->def->name, mon->eventmonitorpath);
            /* CH process(Writer) is blocked at this point as EventHandler(Reader)
             * fails to open the FIFO.
             */
            return NULL;
        }
        mon->eventmonitorfd = event_monitor_fd;
        VIR_DEBUG("%s: Opened the event monitor FIFO(%s)", vm->def->name, mon->eventmonitorpath);

        // Attach all devices from the config to the PCI bus
        if (chAssignPciAddresses(vm->def, vm)) {
            virReportError(VIR_ERR_INTERNAL_ERROR,
                        "Failed to assign addresses to PCI devices defined in XML!");
            return NULL;
        }

        /* now has its own reference */
        mon->vm = virObjectRef(vm);

        if (virCHStartEventHandler(mon) < 0)
            return NULL;

        virInhibitorHold(driver->inhibitor);
    }

    return g_steal_pointer(&mon);
}

virCHMonitor *
virCHMonitorNew(virDomainObj *vm, virCHDriverConfig *cfg, int logfile)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autoptr(virCHMonitor) mon = NULL;
    g_autoptr(virCommand) cmd = NULL;
    int socket_fd = 0;
    int event_monitor_fd;
    int rv;

    if (virCHMonitorInitialize() < 0)
        return NULL;

    if (!(mon = virObjectLockableNew(virCHMonitorClass)))
        return NULL;

    VIR_WITH_OBJECT_LOCK_GUARD(mon) {
        /* avoid VIR_FORCE_CLOSE()-ing garbage fd value in virCHMonitorClose */
        mon->eventmonitorfd = -1;

        if (!vm->def) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("VM is not defined"));
            return NULL;
        }

        /* prepare to launch Cloud-Hypervisor socket */
        mon->socketpath = g_strdup_printf("%s/%s-socket", cfg->stateDir, vm->def->name);
        if (g_mkdir_with_parents(cfg->stateDir, 0777) < 0) {
            virReportSystemError(errno,
                                 _("Cannot create socket directory '%1$s'"),
                                 cfg->stateDir);
            return NULL;
        }

        if (g_mkdir_with_parents(cfg->saveDir, 0777) < 0) {
            virReportSystemError(errno,
                                 _("Cannot create save directory '%1$s'"),
                                 cfg->saveDir);
            return NULL;
        }

        /* Event monitor file to listen for VM state changes */
        mon->eventmonitorpath = g_strdup_printf("%s/%s-event-monitor-fifo",
                                                cfg->stateDir, vm->def->name);
        if (virFileExists(mon->eventmonitorpath)) {
            VIR_WARN("Monitor file (%s) already exists, trying to delete!",
                      mon->eventmonitorpath);
            if (virFileRemove(mon->eventmonitorpath, -1, -1) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR,
                               _("Failed to remove the file: %1$s"),
                               mon->eventmonitorpath);
                return NULL;
            }
        }

        if (mkfifo(mon->eventmonitorpath, S_IWUSR | S_IRUSR) < 0 &&
                errno != EEXIST) {
            virReportSystemError(errno, "%s",
                                 _("Cannot create monitor FIFO"));
            return NULL;
        }

        VIR_DEBUG("Start emulator with cmd: %s", vm->def->emulator);

        cmd = virCommandNew(vm->def->emulator);
        virCommandSetOutputFD(cmd, &logfile);
        virCommandSetErrorFD(cmd, &logfile);
        virCommandNonblockingFDs(cmd);
        virCommandSetUmask(cmd, 0x002);

        socket_fd = chMonitorCreateSocket(mon->socketpath);
        if (socket_fd < 0) {
            virReportSystemError(errno,
                                 _("Cannot create socket '%1$s'"),
                                 mon->socketpath);
            return NULL;
        }

        virCommandAddArg(cmd, "--api-socket");
        virCommandAddArgFormat(cmd, "fd=%d", socket_fd);
        virCommandPassFD(cmd, socket_fd, VIR_COMMAND_PASS_FD_CLOSE_PARENT);
        virCommandAddArg(cmd, "--log-format");
        virCommandAddArg(cmd, "\"cloud-hypervisor: {wallclock}: <{thread}> {level}:{location} -- {msg}\"");
        virCommandAddArg(cmd, "--no-shutdown");
        virCommandAddArg(cmd, "-v");
        virCommandAddArg(cmd, "--seccomp");
        virCommandAddArg(cmd, "log");
        virCommandAddArg(cmd, "--event-monitor");
        virCommandAddArgFormat(cmd, "path=%s", mon->eventmonitorpath);
        virCommandSetPidFile(cmd, priv->pidfile);
        virCommandDaemonize(cmd);

        /* launch Cloud-Hypervisor socket */
        if (virCommandRun(cmd, NULL) < 0) {
            VIR_DEBUG("CH vm=%p name=%s failed to spawn",
                      vm, vm->def->name);
            return NULL;
        }

        if ((rv = virPidFileReadPath(priv->pidfile, &vm->pid)) < 0) {
            virReportSystemError(-rv,
                                 _("Domain %1$s didn't show up"),
                                 vm->def->name);
            goto error;
        }
        VIR_DEBUG("CH vm=%p name=%s running with pid=%lld",
                  vm, vm->def->name, (long long)vm->pid);

        /* open the reader end of fifo before start Event Handler */
        while ((event_monitor_fd = open(mon->eventmonitorpath, O_RDONLY)) < 0) {
            if (errno == EINTR) {
                /* 100 milli seconds */
                g_usleep(100000);
                continue;
            }
            /* Any other error should be a BUG(kernel/libc/libvirtd)
             * (ENOMEM can happen on exceeding per-user limits)
             */
            VIR_ERROR(_("%1$s: Failed to open the event monitor FIFO(%2$s) read end!"),
                      vm->def->name, mon->eventmonitorpath);
            /* CH process(Writer) is blocked at this point as EventHandler(Reader)
             * fails to open the FIFO.
             */
            goto error;
        }
        mon->eventmonitorfd = event_monitor_fd;
        VIR_DEBUG("%s: Opened the event monitor FIFO(%s)", vm->def->name, mon->eventmonitorpath);

        /* now has its own reference */
        mon->vm = virObjectRef(vm);

        if (virCHStartEventHandler(mon) < 0)
            goto error;
    }

    return g_steal_pointer(&mon);

 error:
    /* Kill the already spawned VMM process or it lingers unmanaged forever. */
    if (vm->pid > 0) {
        if (virProcessKillPainfully(vm->pid, true) < 0) {
            VIR_WARN("Failed to wait for cloud-hypervisor process %lld of domain %s to exit",
                     (long long)vm->pid, vm->def->name);
        }
        vm->pid = 0;
    }
    return NULL;
}

static void virCHMonitorDispose(void *opaque)
{
    virCHMonitor *mon = opaque;

    VIR_DEBUG("mon=%p", mon);
    VIR_FORCE_CLOSE(mon->eventmonitorfd);
    g_clear_pointer(&mon->socketpath, g_free);
    g_clear_pointer(&mon->eventmonitorpath, g_free);
    virCHMonitorThreadInfoFree(mon);
    virObjectUnref(mon->vm);
}

void virCHMonitorClose(virCHMonitor *mon)
{
    if (!mon)
        return;

    VIR_WITH_OBJECT_LOCK_GUARD(mon) {
        if (mon->socketpath) {
            if (virFileRemove(mon->socketpath, -1, -1) < 0 &&
                errno != ENOENT) {
                VIR_WARN("Unable to remove CH socket file '%s': %s",
                         mon->socketpath, g_strerror(errno));
                }
            g_clear_pointer(&mon->socketpath, g_free);
        }

        virCHStopEventHandler(mon);
        if (mon->eventmonitorfd >= 0) {
            VIR_FORCE_CLOSE(mon->eventmonitorfd);
        }
        if (mon->eventmonitorpath) {
            if (virFileRemove(mon->eventmonitorpath, -1, -1) < 0) {
                VIR_WARN("Unable to remove CH event monitor file '%s'",
                         mon->eventmonitorpath);
            }
            g_clear_pointer(&mon->eventmonitorpath, g_free);
        }
    }

    virObjectUnref(mon);
}

static int
virCHMonitorCurlPerform(CURL *handle)
{
    CURLcode errorCode;
    long responseCode = 0;

    errorCode = curl_easy_perform(handle);

    if (errorCode != CURLE_OK) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("curl_easy_perform() returned an error: %1$s (%2$d)"),
                       curl_easy_strerror(errorCode), errorCode);
        return -1;
    }

    errorCode = curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE,
                                  &responseCode);

    if (errorCode != CURLE_OK) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("curl_easy_getinfo(CURLINFO_RESPONSE_CODE) returned an error: %1$s (%2$d)"),
                       curl_easy_strerror(errorCode),
                       errorCode);
        return -1;
    }

    if (responseCode < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("curl_easy_getinfo(CURLINFO_RESPONSE_CODE) returned a negative response code"));
        return -1;
    }

    return responseCode;
}

struct curl_data {
    char *content;
    size_t size;
};

static size_t
curl_callback(void *contents, size_t size, size_t nmemb, void *userp)
{
    size_t content_size = size * nmemb;
    struct curl_data *data = userp;

    if (content_size == 0)
        return content_size;

    data->content = g_realloc(data->content, data->size + content_size);

    memcpy(&(data->content[data->size]), contents, content_size);
    data->size += content_size;

    return content_size;
}

typedef struct _HttpResponse {
    int code;
    /* Owned JSON. May be NULL if there is no (valid) JSON response. */
    virJSONValue *json;
} HttpResponse;

/*
 * Performs an HTTP request with JSON as content type.
 *
 * - Supports multiple methods (GET, PUT)
 * - Supports optional payload
 * - Returns payload parsed as JSON (may be NULL)
 */
static HttpResponse
virCHMonitorRequest(virCHMonitor *mon,
                    const char *endpoint,
                    const char *payload,
                    // "GET" or "PUT"
                    const char *method,
                    // If true, the callee takes ownership of the returned JSON (if not NULL).
                    bool parse_payload_as_json,
                    bool log)
{
    g_autofree char *url = NULL;
    virJSONValue *retJson = NULL;
    int responseCode = 0;
    struct curl_data data = {0};
    struct curl_slist *headers = NULL;
    CURL *handle = NULL;

    url = g_strdup_printf("%s/%s", URL_ROOT, endpoint);

    VIR_WITH_OBJECT_LOCK_GUARD(mon) {
        handle = curl_easy_init();
        curl_easy_setopt(handle, CURLOPT_UNIX_SOCKET_PATH, mon->socketpath);
        curl_easy_setopt(handle, CURLOPT_URL, url);
        curl_easy_setopt(handle, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, NULL);
        curl_easy_setopt(handle, CURLOPT_INFILESIZE, 0L);
        headers = curl_slist_append(headers, "Accept: application/json");
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method);
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
        if (payload) {
            curl_easy_setopt(handle, CURLOPT_POSTFIELDS, payload);
        }
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, curl_callback);
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, (void *)&data);
        responseCode = virCHMonitorCurlPerform(handle);
        curl_easy_cleanup(handle);
    }

    data.content = g_realloc(data.content, data.size + 1);
    data.content[data.size] = 0;

    if (parse_payload_as_json && data.size != 0) {
        retJson = virJSONValueFromString(data.content);
    }

    if (log) {
        DBG("HTTP request was: %s /%s", method, endpoint);
        DBG("HTTP response code from CH: %d", responseCode);
        if (data.size) {
            DBG("Response = %s", data.content);
        }
    }

    curl_slist_free_all(headers);
    g_free(data.content);

    return (HttpResponse) {
        .code = responseCode,
        // This may be null if
        // - caller doesn't request a JSON response
        // - server response could not be parsed as JSON
        .json = retJson
    };
}

int
virCHMonitorPutNoResponse(virCHMonitor *mon, const char *endpoint,
                          const char *payload)
{
    int responseCode = virCHMonitorRequest(mon, endpoint, payload, "PUT", false, true).code;

    return (responseCode == 200 || responseCode == 204) ? 0 : -1;
}

virJSONValue*
virCHMonitorPut(virCHMonitor *mon, const char *endpoint,
                const char *payload)
{
    HttpResponse response = virCHMonitorRequest(mon, endpoint, payload, "PUT", true, true);

    if (response.code == 200 || response.code == 204) {
        return g_steal_pointer(&response.json);
    }

    virJSONValueFree(response.json);

    return NULL;
}

static int
virCHMonitorGet(virCHMonitor *mon, const char *endpoint, virJSONValue **response, bool log)
{
    HttpResponse http_response = virCHMonitorRequest(mon, endpoint, NULL, "GET", true, log);

    if (http_response.json) {
        *response = g_steal_pointer(&http_response.json);
    } else {
        *response = NULL;
    }

    return (http_response.code == 200 || http_response.code == 204) ? 0 : -1;
}

static void
virCHMonitorThreadInfoFree(virCHMonitor *mon)
{
    mon->nthreads = 0;
    VIR_FREE(mon->threads);
}

static size_t
virCHMonitorRefreshThreadInfo(virCHMonitor *mon)
{
    virCHMonitorThreadInfo *info = NULL;
    g_autofree pid_t *tids = NULL;
    virDomainObj *vm = mon->vm;
    size_t ntids = 0;
    size_t i;


    virCHMonitorThreadInfoFree(mon);
    if (virProcessGetPids(vm->pid, &ntids, &tids) < 0)
        return 0;

    info = g_new0(virCHMonitorThreadInfo, ntids);
    for (i = 0; i < ntids; i++) {
        g_autofree char *proc = NULL;
        g_autofree char *data = NULL;

        proc = g_strdup_printf("/proc/%d/task/%d/comm",
                               (int)vm->pid, (int)tids[i]);

        if (virFileReadAll(proc, (1 << 16), &data) < 0) {
            continue;
        }

        VIR_DEBUG("VM PID: %d, TID %d, COMM: %s",
                  (int)vm->pid, (int)tids[i], data);
        // Allow thread names such as "vcpu-throttle"
        if (STRPREFIX(data, "vcpu") && !STRPREFIX(data, "vcpu-") && !STRPREFIX(data, "vcpu_")) {
            int cpuid;
            char *tmp;

            if (virStrToLong_i(data + 4, &tmp, 0, &cpuid) < 0) {
                VIR_WARN("vCPU index is not specified correctly (obtained from thread name \"%s\")", data);
                continue;
            }
            info[i].type = virCHThreadTypeVcpu;
            info[i].vcpuInfo.tid = tids[i];
            info[i].vcpuInfo.online = true;
            info[i].vcpuInfo.cpuid = cpuid;
            VIR_DEBUG("vcpu%d -> tid: %d", cpuid, tids[i]);
        } else if (STRPREFIX(data, "_disk") || STRPREFIX(data, "_net") ||
                   STRPREFIX(data, "_rng")) {
            /* Prefixes used by cloud-hypervisor for IO Threads are captured at
             * https://github.com/cloud-hypervisor/cloud-hypervisor/blob/main/vmm/src/device_manager.rs */
            info[i].type = virCHThreadTypeIO;
            info[i].ioInfo.tid = tids[i];
            virStrcpy(info[i].ioInfo.thrName, data, VIRCH_THREAD_NAME_LEN - 1);
        } else {
            info[i].type = virCHThreadTypeEmulator;
            info[i].emuInfo.tid = tids[i];
            virStrcpy(info[i].emuInfo.thrName, data, VIRCH_THREAD_NAME_LEN - 1);
        }
        mon->nthreads++;

    }
    mon->threads = info;

    return mon->nthreads;
}

/**
 * virCHMonitorGetThreadInfo:
 * @mon: Pointer to the monitor
 * @refresh: Refresh thread info or not
 *
 * Retrieve thread info and store to @threads
 *
 * Returns count of threads on success.
 */
size_t
virCHMonitorGetThreadInfo(virCHMonitor *mon,
                          bool refresh,
                          virCHMonitorThreadInfo **threads)
{
    int nthreads = 0;

    if (refresh)
        nthreads = virCHMonitorRefreshThreadInfo(mon);

    *threads = mon->threads;

    return nthreads;
}

int
virCHMonitorPowerButton(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_POWER_BUTTON, NULL);
}

int
virCHMonitorShutdownVMM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VMM_SHUTDOWN, NULL);
}

int
virCHMonitorCreateVM(virCHDriver *driver, virCHMonitor *mon)
{
    HttpResponse http_response = {0};
    g_autofree char *payload = NULL;

    if (virCHMonitorBuildVMJson(driver, mon->vm->def, &payload) != 0)
        return -1;

    http_response = virCHMonitorRequest(mon, URL_VM_CREATE, payload, "PUT", false, true);

    return (http_response.code == 200 || http_response.code == 204) ? 0 : -1;
}

int
virCHMonitorBootVM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_BOOT, NULL);
}

int
virCHMonitorShutdownVM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_SHUTDOWN, NULL);
}

int
virCHMonitorRebootVM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_REBOOT, NULL);
}

int
virCHMonitorSuspendVM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_Suspend, NULL);
}

int
virCHMonitorResumeVM(virCHMonitor *mon)
{
    return virCHMonitorPutNoResponse(mon, URL_VM_RESUME, NULL);
}

int
virCHMonitorSaveVM(virCHMonitor *mon,
                   const char *to)
{
    HttpResponse http_response = {0};
    g_autofree char *path_url = NULL;
    g_autofree char *payload = NULL;

    path_url = g_strdup_printf("file://%s", to);
    if (virCHMonitorBuildKeyValueStringJson(&payload, "destination_url", path_url) != 0)
        return -1;

    http_response = virCHMonitorRequest(mon, URL_VM_SAVE, payload, "PUT", false, true);

    return (http_response.code == 200 || http_response.code == 204) ? 0 : -1;
}

int virCHMonitorRemoveDevice(virCHMonitor *mon,
                             const char* device_id)
{
    HttpResponse http_response = {0};
    g_autofree char *payload = NULL;

    if (virCHMonitorBuildKeyValueStringJson(&payload, "id", device_id) != 0)
        return -1;

    http_response = virCHMonitorRequest(mon, URL_VM_REMOVE_DEVICE, payload, "PUT", false, true);

    return (http_response.code == 200 || http_response.code == 204) ? 0 : -1;
}

#define VIR_CH_SEND_MIGRATION_ATTEMPTS 3
#define VIR_CH_SEND_MIGRATION_RETRY_DELAY_MS 1000
#define VIR_CH_MIGRATION_START_WAIT_ATTEMPTS 30
#define VIR_CH_MIGRATION_START_WAIT_MS 100

typedef enum {
    VIR_CH_MIGRATION_START_WAIT_STARTED = 0,
    VIR_CH_MIGRATION_START_WAIT_RETRY,
    VIR_CH_MIGRATION_START_WAIT_ERROR,
} virCHMonitorMigrationStartWaitResult;

/**
 * Issue a send-migration request, which dispatches a migration asynchronously.
 * A successful response only means Cloud Hypervisor accepted the request.
 *
 * Please poll vm.migration-progress to determine if the migration actually
 * started or if a retry is necessary.
 *
 * Returns 0 on success, -1 on error.
 */
static int
virCHMonitorMigrationSendRequest(virCHMonitor *mon,
                                     const char *payload)
{
    HttpResponse http_response = { 0 };

    http_response = virCHMonitorRequest(mon,
                                        URL_VM_SEND_MIGRATION,
                                        payload,
                                        "PUT",
                                        false,
                                        true);

    return (http_response.code == 200 || http_response.code == 204) ? 0 : -1;
}

/**
 * Wait until Cloud Hypervisor reports that the migration has successfully,
 * started (connection established, handshake succeeded).
 *
 * Returns STARTED once CH has successfully reported that the migration has
 * started, RETRY if a new send-migration request may be necessary or ERROR
 * for unrecoverable failures.
 */
static virCHMonitorMigrationStartWaitResult
virCHMonitorMigrationWaitForStart(virCHMonitor *mon)
{
    for (unsigned int attempt = 0; attempt < VIR_CH_MIGRATION_START_WAIT_ATTEMPTS; attempt++) {
        chMigrationProgress progress = { 0 };

        /*
         * send-migrations API contract promises that the migration-progress
         * endpoint is populated. This check is only for extra fail-safety.
         */
        if (chMonitorJSONGetMigrationStatsReply(mon, &progress) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("Migration progress unavailable after successful send-migration request"));
            return VIR_CH_MIGRATION_START_WAIT_ERROR;
        }

        switch (progress.state) {
            case VIR_CH_MIGRATION_PROGRESS_STATE_ONGOING:
                break;
            case VIR_CH_MIGRATION_PROGRESS_STATE_FAILED:
                DBG("Migration of VM %s failed: %s", mon->vm->def->name, progress.error_msg);
                return VIR_CH_MIGRATION_START_WAIT_RETRY;
            case VIR_CH_MIGRATION_PROGRESS_STATE_CANCELLED:
                virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                               _("Migration was unexpectedly cancelled"));
                return VIR_CH_MIGRATION_START_WAIT_ERROR;
            case VIR_CH_MIGRATION_PROGRESS_STATE_FINISHED:
                /* unlikely but could happen for fast internet and tiny VMs */
                DBG("Migration of VM %s already finished", mon->vm->def->name);
                return VIR_CH_MIGRATION_START_WAIT_STARTED;
            case VIR_CH_MIGRATION_PROGRESS_STATE_INVALID:
            case VIR_CH_MIGRATION_PROGRESS_STATE_LAST:
            default:
                virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                               _("Migration has unexpected state"));
                return VIR_CH_MIGRATION_START_WAIT_ERROR;
        }

        /*
         * Accept STARTED and later phases. The migration may advance to memory
         * transfer between two polls, but every later phase implies the
         * handshake completed and migration startup succeeded.
         */
        if (progress.ongoing_phase >= VIR_CH_MIGRATION_PROGRESS_ONGOING_PHASE_STARTED) {
            DBG("Migration of VM %s is successfully started", mon->vm->def->name);
            return VIR_CH_MIGRATION_START_WAIT_STARTED;
        }

        if (attempt + 1 < VIR_CH_MIGRATION_START_WAIT_ATTEMPTS) {
            DBG("Migration startup of VM %s still pending, current phase is '%s'",
                mon->vm->def->name,
                virCHMigrationProgressOngoingPhaseTypeToString(progress.ongoing_phase));
            g_usleep(VIR_CH_MIGRATION_START_WAIT_MS * 1000);
            continue;
        }

        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("Migration did not reach started phase, current phase is '%1$s'"),
                       virCHMigrationProgressOngoingPhaseTypeToString(progress.ongoing_phase));
        return VIR_CH_MIGRATION_START_WAIT_ERROR;
    }

    return VIR_CH_MIGRATION_START_WAIT_ERROR;
}

/**
 * Dispatches a migration via the send-migration call and gracefully waits
 * until the migration has actually started (connection established,
 * handshake succeeded).
 *
 * If the worker reports FAILED before startup, it retries up to
 * VIR_CH_SEND_MIGRATION_ATTEMPTS times to work around the most-likely
 * error case of "connection refused" (receiver was not listening yet).
 *
 * Returns 0 on success, -1 on error.
 */
static int
virCHMonitorMigrationStart(virCHMonitor *mon,
                           const char *payload)
{
    for (unsigned int attempt = 0; attempt < VIR_CH_SEND_MIGRATION_ATTEMPTS; attempt++) {
        virCHMonitorMigrationStartWaitResult waitResult;

        if (virCHMonitorMigrationSendRequest(mon, payload) < 0) {
            if (attempt + 1 < VIR_CH_SEND_MIGRATION_ATTEMPTS) {
                DBG("Send VM %s attempt %u/%u failed - retrying",
                     mon->vm->def->name, attempt + 1, VIR_CH_SEND_MIGRATION_ATTEMPTS);
                g_usleep(VIR_CH_SEND_MIGRATION_RETRY_DELAY_MS * 1000);
                continue;
            }

            /*
             * virCHMonitorRequest() already logs the HTTP status and response.
             */
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s", _("Error sending VM"));
            return -1;
        }

        // We may only permit libvirt to continue into the long completion wait
        // for the live-migration after receiving STARTED.
        waitResult = virCHMonitorMigrationWaitForStart(mon);

        switch (waitResult) {
            case VIR_CH_MIGRATION_START_WAIT_STARTED:
                return 0;
            case VIR_CH_MIGRATION_START_WAIT_RETRY:
                if (attempt + 1 < VIR_CH_SEND_MIGRATION_ATTEMPTS) {
                    DBG("Migration startup attempt %u/%u of VM %s failed - retrying send-migration",
                        attempt + 1, VIR_CH_SEND_MIGRATION_ATTEMPTS, mon->vm->def->name);
                    g_usleep(VIR_CH_SEND_MIGRATION_RETRY_DELAY_MS * 1000);
                    continue;
                }

                virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                               _("Migration failed"));
                return -1;
            case VIR_CH_MIGRATION_START_WAIT_ERROR:
            default:
                virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                               _("Error while waiting for migration to start"));
                return -1;
            }
    }

    return -1;
}

int virCHMonitorMigrationSend(virCHMonitor *mon,
                              const char *dst_uri,
                              unsigned parallel_connections,
                              bool use_tls,
                              char *tls_dir)
{
    int ret = -1;
    g_autoptr(virJSONValue) content = virJSONValueNewObject();
    g_autofree char *payload = NULL;

    if (virJSONValueObjectAppendString(content, "destination_url", dst_uri) < 0) {
        ret = -1;
        goto out;
    }
    if (virJSONValueObjectAppendBoolean(content, "keep_alive", true) < 0) {
        ret = -1;
        goto out;
    }

    if (parallel_connections > 1) {
        if (virJSONValueObjectAppendNumberInt(content, "connections", parallel_connections) != 0) {
            ret = -1;
            goto out;
        }
    }

    if (use_tls) {
      if (!virFileExists(tls_dir)) {
        virReportError(
            VIR_ERR_CONF_SYNTAX,
            _("migrate_tls_x509_cert_dir directory '%1$s' does not exist"),
            tls_dir);
        ret = -1;
        goto out;
      }

      if (virJSONValueObjectAppendString(content, "tls_dir", tls_dir) != 0) {
        ret = -1;
        goto out;
      }
    }

    if (!(payload = virJSONValueToString(content, false))) {
        ret = -1;
        goto out;
    }

    DBG("Send VM to url %s json %s", dst_uri, payload);

    ret = virCHMonitorMigrationStart(mon, payload);

out:
    return ret;
}

// Copied from ch_process.c
static int
chMonitorSocketConnect(virCHMonitor *mon)
{
    struct sockaddr_un server_addr = { };
    int sock;

    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) {
        virReportSystemError(errno, "%s", _("Failed to open a UNIX socket"));
        return -1;
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sun_family = AF_UNIX;
    if (virStrcpyStatic(server_addr.sun_path, mon->socketpath) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("UNIX socket path '%1$s' too long"),
                       mon->socketpath);
        goto error;
    }

    if (connect(sock, (struct sockaddr *)&server_addr,
                sizeof(server_addr)) == -1) {
        virReportSystemError(errno, "%s", _("Failed to connect to mon socket"));
        goto error;
    }

    return sock;
 error:
    VIR_FORCE_CLOSE(sock);
    return -1;
}
static int
virCHRestoreCreateNetworkDevices(virCHDriver *driver,
                                 virDomainDef *vmdef,
                                 int **vmtapfds,
                                 size_t *nvmtapfds,
                                 int **nicindexes,
                                 size_t *nnicindexes)
{
    size_t i, j;
    size_t tapfd_len;
    size_t index_vmtapfds;
    for (i = 0; i < vmdef->nnets; i++) {
        g_autofree int *tapfds = NULL;
        tapfd_len = vmdef->nets[i]->driver.virtio.queues;
        if (virCHDomainValidateActualNetDef(vmdef->nets[i]) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("net definition failed validation"));
            return -1;
        }
        tapfds = g_new0(int, tapfd_len);
        memset(tapfds, -1, (tapfd_len) * sizeof(int));

        /* Connect Guest interfaces */
        if (virCHConnetNetworkInterfaces(driver, vmdef, vmdef->nets[i], tapfds,
                                          nicindexes, nnicindexes) < 0)
            return -1;

        index_vmtapfds = *nvmtapfds;
        VIR_EXPAND_N(*vmtapfds, *nvmtapfds, tapfd_len);
        for (j = 0; j < tapfd_len; j++) {
            VIR_APPEND_ELEMENT_INPLACE(*vmtapfds, index_vmtapfds, tapfds[j]);
        }
    }
    return 0;
}

int virCHMonitorMigrationReceive(virCHMonitor *mon,
                                 const char *rcv_uri,
                                 virDomainDef *vmdef,
                                 virCHDriver *driver,
                                 virCond *cond,
                                 char *tcp_serial_url,
                                 bool use_tls,
                                 virJSONValue *mem_zones)
{
    size_t i = 0;
    VIR_AUTOCLOSE mon_sockfd = -1;
    g_autofree char *payload = NULL;
    g_autofree char *receiveJson = NULL;
    g_autofree char *response = NULL;
    g_autoptr(virJSONValue) content = virJSONValueNewObject();
    g_autofree int *tapfds = NULL;
    g_autofree int *nicindexes = NULL;
    size_t ntapfds = 0;
    size_t nnicindexes = 0;
    g_auto(virBuffer) buf = VIR_BUFFER_INITIALIZER;
    g_auto(virBuffer) http_headers = VIR_BUFFER_INITIALIZER;
    size_t payload_len;
    g_autoptr(virJSONValue) net_json = NULL;
    int rc = 0;

    DBG("In virCHMonitorMigrationReceive");

    if (virJSONValueObjectAppendString(content, "receiver_url", rcv_uri) < 0) {
        DBG("virJSONValueObjectAppendString failed for receiver_url");
        rc = -1;
        goto err;
    }

    if (vmdef->nserials > 0 && vmdef->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_TCP) {
        DBG("TCP serial in use. Pass adapted TCP serial url: %s", tcp_serial_url);
        if (virJSONValueObjectAppendString(content, "tcp_serial_url", tcp_serial_url) < 0) {
            DBG("virJSONValueObjectAppendString failed for tcp_serial_url");
            rc = -1;
            goto err;
        }
    }

    if (vmdef->numa && virDomainNumaGetNodeCount(vmdef->numa)) {
        virJSONValue *zones = virJSONValueObjectGetArray(mem_zones, "zones");
        g_autoptr(virJSONValue) updates = virJSONValueNewArray();

        DBG("Append numa data to request");
        if (!zones) {
            rc = -1;
            goto err;
        }

        for (i = 0; i < virJSONValueArraySize(zones); i++) {
            virJSONValue *zone = virJSONValueArrayGet(zones, i);
            const char *id = virJSONValueObjectGetString(zone, "id");
            g_autoptr(virJSONValue) update = virJSONValueNewObject();
            unsigned long long host_node;

            if (!id ||
                virJSONValueObjectAppendString(update, "id", id) < 0 ||
                virJSONValueObjectGetNumberUlong(zone, "host_numa_node", &host_node) != 0 ||
                virJSONValueObjectAppendNumberUlong(update, "host_numa_node", host_node) < 0 ||
                virJSONValueArrayAppend(updates, &update) < 0) {
                rc = -1;
                goto err;
            }
        }

        if (virJSONValueObjectAppend(content, "zone_updates", &updates) < 0) {
            DBG("virJSONValueObjectAppend failed for zone_updates");
            rc = -1;
            goto err;
        }
    }

    /* Pass the netconfig needed to restore with new netfds */
	// TODO we need to do the same with disk devices I think!
    if (vmdef->nnets) {
        g_autoptr(virJSONValue) nets = virJSONValueNewArray();
        for (i = 0; i < vmdef->nnets; i++) {
            g_autofree char *id = NULL;
            // This is set to 0 in domain_conf.c always. Figure out how to
            // handle this properly!
            if (vmdef->nets[i]->driver.virtio.queues == 0) {
                /* "queues" here refers to queue pairs. When 0, initialize
                * queue pairs to 1.
                */
                vmdef->nets[i]->driver.virtio.queues = 1;
            }
            net_json = virJSONValueNewObject();

            if (virJSONValueObjectAppendString(net_json, "id", vmdef->nets[i]->info.alias) < 0) {
                DBG("virJSONValueObjectAppendString failed for id");
                rc = -1;
                goto err;
            }
            if (virJSONValueObjectAppendNumberInt(net_json, "num_fds", vmdef->nets[i]->driver.virtio.queues)) {
                DBG("virJSONValueObjectAppendNumberInt failed for num_fds");
                rc = -1;
                goto err;
            }
            if (virJSONValueArrayAppend(nets, &net_json) < 0) {
                DBG("virJSONValueObjectAppend failed for net_json");
                rc = -1;
                goto err;
            }
        }
        if (virJSONValueObjectAppend(content, "net_fds", &nets)) {
            DBG("virJSONValueObjectAppend failed for net_fds");
            rc = -1;
            goto err;
        }
    }

    if (use_tls) {
        if (!virFileExists(driver->config->migrateTLSx509certdir)) {
            virReportError(
                    VIR_ERR_CONF_SYNTAX,
                    _("migrate_tls_x509_cert_dir directory '%1$s' does not exist"),
                    driver->config->migrateTLSx509certdir);
            rc = -1;
            goto err;
        }

        if (virJSONValueObjectAppendString(content, "tls_dir", driver->config->migrateTLSx509certdir) != 0) {
            rc = -1;
            goto err;
        }
    }

    if (!(receiveJson = virJSONValueToString(content, false))) {
        DBG("virJSONValueToString failed");
        rc = -1;
        goto err;
    }

    DBG("Receive VM from url %s json: %s", rcv_uri, receiveJson);

    if ((mon_sockfd = chMonitorSocketConnect(mon)) < 0) {
        DBG("socket connect failed");
        rc = -1;
        goto err;
    }

    if (virCHRestoreCreateNetworkDevices(driver, vmdef, &tapfds, &ntapfds, &nicindexes, &nnicindexes) < 0) {
        DBG("virCHRestoreCreateNetworkDevices failed");
        rc = -1;
        goto err_close_fds;
    }

    /* Bring up netdevs before restoring vm */
    if (virDomainInterfaceStartDevices(vmdef) < 0) {
        DBG("virDomainInterfaceStartDevices failed");
        rc = -1;
        goto err_close_fds;
    }

    virBufferAddLit(&http_headers, "PUT /api/v1/vm.receive-migration HTTP/1.1\r\n");
    virBufferAddLit(&http_headers, "Host: localhost\r\n");
    virBufferAddLit(&http_headers, "Content-Type: application/json\r\n");
    virBufferAsprintf(&buf, "%s", virBufferCurrentContent(&http_headers));
    virBufferAsprintf(&buf, "Content-Length: %zu\r\n\r\n", strlen(receiveJson));
    virBufferAsprintf(&buf, "%s", receiveJson);
    payload_len = virBufferUse(&buf);
    payload = virBufferContentAndReset(&buf);

    // We setup all the network devices and stuff, so let the main thread
    // continue Main thread will leave the chDomainMigratePrepare3 function so
    // that the migration protocol can continue.
    virCondSignal(cond);

    if (chSocketSendMsgWithFDs(mon_sockfd, payload, payload_len, tapfds, ntapfds) < 0) {
        rc = -1;
        goto out_close_fds;
    }

    // This is a tricky piece of code because a lot can happen behind the curtons.
    //
    // We need to close the FDs as soon as chSocketSendMsgWithFDs is done. Otherwise,
    // the will never be closed if an error happens during live migration on the sender
    // side which causes this thread to be cancelled during chSocketProcessHttpResponse.
    //
    // This cancellation is necessary because otherwise we would block indefinitely in
    // a recv() system call during chSocketProcessHttpResponse. Closing the FDs here
    // it totally fine because they have already been transmitted during chSocketSendMsgWithFDs,
    // but makes the code a little bit ugly.
    //
    // See chDomainMigrateFinish3 for more details.
    if (ntapfds) {
        chCloseFDs(tapfds, ntapfds);
        // Don't close the FDs again when we leave this function.
        ntapfds = 0;
    }

    if (chSocketProcessHttpResponse(mon_sockfd, false) < 0) {
        virReportSystemError(errno, "%s",
                             _("Failed to recv http response from CHV"));
        rc = -1;
        goto out;
    }

out_close_fds:
    if (ntapfds)
        chCloseFDs(tapfds, ntapfds);

out:
    return rc;

err_close_fds:
    if (ntapfds)
        chCloseFDs(tapfds, ntapfds);
err:
    // We need to signal here to wakeup the receiver thread
    // so it can fail gracefully.
    virCondSignal(cond);
    return rc;
}

int
virCHMonitorBuildRestoreJson(virDomainDef *vmdef,
                             const char *from,
                             char **jsonstr)
{
    size_t i;
    g_autoptr(virJSONValue) restore_json = virJSONValueNewObject();
    g_autofree char *path_url = g_strdup_printf("file://%s", from);

    if (virJSONValueObjectAppendString(restore_json, "source_url", path_url))
        return -1;

    /* Pass the netconfig needed to restore with new netfds */
    if (vmdef->nnets) {
        g_autoptr(virJSONValue) nets = virJSONValueNewArray();
        for (i = 0; i < vmdef->nnets; i++) {
            g_autoptr(virJSONValue) net_json = virJSONValueNewObject();

            // This is set to 0 in domain_conf.c always. Figure out how to
            // handle this properly!
            if (vmdef->nets[i]->driver.virtio.queues == 0) {
                /* "queues" here refers to queue pairs. When 0, initialize
                 * queue pairs to 1.
                 */
                vmdef->nets[i]->driver.virtio.queues = 1;
            }

            if (virJSONValueObjectAppendString(net_json, "id", vmdef->nets[i]->info.alias) < 0)
                return -1;
            if (virJSONValueObjectAppendNumberInt(net_json, "num_fds", vmdef->nets[i]->driver.virtio.queues))
                return -1;
            if (virJSONValueArrayAppend(nets, &net_json) < 0)
                return -1;
        }
        if (virJSONValueObjectAppend(restore_json, "net_fds", &nets))
            return -1;
    }

    if (!(*jsonstr = virJSONValueToString(restore_json, false)))
        return -1;

    return 0;
}

/**
 * virCHMonitorGetInfo:
 * @mon: Pointer to the monitor
 * @info: Get VM info
 *
 * Retrieve the VM info and store in @info
 *
 * Returns 0 on success.
 */
int
virCHMonitorGetInfo(virCHMonitor *mon, virJSONValue **info)
{
    return virCHMonitorGet(mon, URL_VM_INFO, info, true);
}

/**
 * virCHMonitorGetIOThreads:
 * @mon: Pointer to the monitor
 * @iothreads: Location to return array of IOThreadInfo data
 *
 * Retrieve the list of iothreads defined/running for the machine
 *
 * Returns count of IOThreadInfo structures on success
 *        -1 on error.
 */
int
virCHMonitorGetIOThreads(virCHMonitor *mon,
                         virDomainIOThreadInfo ***iothreads)
{
    size_t nthreads = 0;
    int niothreads = 0;
    int thd_index;
    virDomainIOThreadInfo **iothreadinfolist = NULL;
    virDomainIOThreadInfo *iothreadinfo = NULL;

    *iothreads = NULL;
    nthreads = virCHMonitorRefreshThreadInfo(mon);

    iothreadinfolist = g_new0(virDomainIOThreadInfo*, nthreads + 1);

    for (thd_index = 0; thd_index < nthreads; thd_index++) {
        g_autoptr(virBitmap) map = NULL;

        if (mon->threads[thd_index].type == virCHThreadTypeIO) {
            iothreadinfo = g_new0(virDomainIOThreadInfo, 1);

            iothreadinfo->iothread_id = mon->threads[thd_index].ioInfo.tid;

            if (!(map = virProcessGetAffinity(iothreadinfo->iothread_id)))
                goto error;

            virBitmapToData(map, &(iothreadinfo->cpumap), &(iothreadinfo->cpumaplen));

            /* Append to iothreadinfolist */
            iothreadinfolist[niothreads] = g_steal_pointer(&iothreadinfo);
            niothreads++;
        }
    }

    VIR_DEBUG("niothreads = %d", niothreads);
    *iothreads = g_steal_pointer(&iothreadinfolist);
    return niothreads;

 error:
    if (iothreadinfolist) {
        for (thd_index = 0; thd_index < niothreads; thd_index++)
            virDomainIOThreadInfoFree(iothreadinfolist[thd_index]);
        VIR_FREE(iothreadinfolist);
    }
    virDomainIOThreadInfoFree(iothreadinfo);
    return -1;
}

G_GNUC_UNUSED static int chMigrationParseProgress(virJSONValue * json, chMigrationProgress * progress) {
    virJSONValue *jsonState = NULL;
    virJSONValue *jsonStateOngoing = NULL;
    virJSONValue *jsonStateCancelled = NULL;
    virJSONValue *jsonStateFinished = NULL;
    virJSONValue *jsonStateFailed = NULL;
    virJSONValue *jsonTransportationMode = NULL;
    virJSONValue *jsonTransportationModeTcp = NULL;
    virJSONValue *jsonMemoryInfo = NULL;

    long long unsigned int tmp_ulong = 0;
    bool tmp_bool = 0;
    const char * tmp_str = NULL;

    if (!json) {
        DBG("Response JSON is NULL");
        return -1;
    }

    if (virJSONValueGetType(json) != VIR_JSON_TYPE_OBJECT) {
        DBG("Response JSON is not an object");
        return -1;
    }

    ignore_value(virJSONValueObjectGetNumberUlong(json, "timestamp_begin_ms", &tmp_ulong));
    progress->timestamp_begin_ms = tmp_ulong;
    ignore_value(virJSONValueObjectGetNumberUlong(json, "timestamp_snapshot_ms", &tmp_ulong));
    progress->timestamp_snapshot_ms = tmp_ulong;
    ignore_value(virJSONValueObjectGetNumberUlong(json, "timestamp_snapshot_relative_ms", &tmp_ulong));
    progress->timestamp_snapshot_relative_ms = tmp_ulong;
    ignore_value(virJSONValueObjectGetNumberUlong(json, "downtime_configured_ms", &tmp_ulong));
    progress->downtime_configured_ms = tmp_ulong;
    ignore_value(virJSONValueObjectGetNumberUlong(json, "downtime_estimated_ms", &tmp_ulong));
    progress->downtime_estimated_ms = tmp_ulong;

    jsonMemoryInfo = virJSONValueObjectGetObject(
        json,
        "memory_transmission_info"
    );

    if (jsonMemoryInfo != NULL) {
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_iteration", &tmp_ulong));
        progress->memory_transmission_info.memory_iteration = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_transmission_bps", &tmp_ulong));
        progress->memory_transmission_info.memory_transmission_bps = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_bytes_total", &tmp_ulong));
        progress->memory_transmission_info.memory_bytes_total = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_bytes_transmitted", &tmp_ulong));
        progress->memory_transmission_info.memory_bytes_transmitted = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_bytes_remaining_iteration", &tmp_ulong));
        progress->memory_transmission_info.memory_bytes_remaining_iteration = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_pages_4k_transmitted", &tmp_ulong));
        progress->memory_transmission_info.memory_pages_4k_transmitted = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_pages_4k_remaining_iteration", &tmp_ulong));
        progress->memory_transmission_info.memory_pages_4k_remaining_iteration = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_pages_constant_count", &tmp_ulong));
        progress->memory_transmission_info.memory_pages_constant_count = tmp_ulong;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonMemoryInfo, "memory_dirty_rate_pps", &tmp_ulong));
        progress->memory_transmission_info.memory_dirty_rate_pps = tmp_ulong;
    }


    progress->state = VIR_CH_MIGRATION_PROGRESS_STATE_INVALID;
    progress->ongoing_phase = VIR_CH_MIGRATION_PROGRESS_ONGOING_PHASE_INVALID;

    jsonState = virJSONValueObjectGetObject(json, "state");
    if (jsonState) {
        jsonStateOngoing = virJSONValueObjectGetObject(
            jsonState,
            virCHMigrationProgressStateTypeToString(VIR_CH_MIGRATION_PROGRESS_STATE_ONGOING)
        );
        jsonStateCancelled = virJSONValueObjectGetObject(
            jsonState,
            virCHMigrationProgressStateTypeToString(VIR_CH_MIGRATION_PROGRESS_STATE_CANCELLED)
        );
        jsonStateFinished = virJSONValueObjectGetObject(
            jsonState,
            virCHMigrationProgressStateTypeToString(VIR_CH_MIGRATION_PROGRESS_STATE_FINISHED)
        );
        jsonStateFailed = virJSONValueObjectGetObject(
            jsonState,
            virCHMigrationProgressStateTypeToString(VIR_CH_MIGRATION_PROGRESS_STATE_FAILED)
        );
    }

    if (jsonStateOngoing != NULL) {
        progress->state = VIR_CH_MIGRATION_PROGRESS_STATE_ONGOING;
        tmp_str = virJSONValueObjectGetString(jsonStateOngoing, "phase");
        if (tmp_str != NULL) {
            progress->ongoing_phase = virCHMigrationProgressOngoingPhaseTypeFromString(tmp_str);
            tmp_str = NULL;
        }
        ignore_value(virJSONValueObjectGetNumberUlong(jsonStateOngoing, "vcpu_throttle_percent", &tmp_ulong));
        progress->vcpu_throttle_percent = tmp_ulong;
    }
    else if (jsonStateCancelled != NULL) {
        progress->state = VIR_CH_MIGRATION_PROGRESS_STATE_CANCELLED;
    }
    else if (jsonStateFinished != NULL) {
        progress->state = VIR_CH_MIGRATION_PROGRESS_STATE_FINISHED;
    }
    else if (jsonStateFailed != NULL) {
        progress->state = VIR_CH_MIGRATION_PROGRESS_STATE_FAILED;
        tmp_str = virJSONValueObjectGetString(jsonStateFailed, "error_msg");
        if (tmp_str) {
            virStrcpyStatic(
                progress->error_msg,
                tmp_str
            );
        }
    }

    jsonTransportationMode = virJSONValueObjectGetObject(
        json,
        "transportation_mode"
    );
    if (jsonTransportationMode) {
        jsonTransportationModeTcp = virJSONValueObjectGetObject(
            jsonTransportationMode,
            "Tcp"
        );
    }

    /* "Local" (and any unknown mode) has no Tcp sub-object. */
    if (jsonTransportationModeTcp) {
        progress->transportation_mode = VIR_CH_MIGRATION_TRANSPORT_MODE_TCP;
        ignore_value(virJSONValueObjectGetNumberUlong(jsonTransportationModeTcp, "connections", &tmp_ulong));
        progress->tcp_connections = tmp_ulong;
        ignore_value(virJSONValueObjectGetBoolean(jsonTransportationModeTcp, "tls", &tmp_bool));
        progress->tcp_tls = tmp_bool;
    } else {
        progress->transportation_mode = VIR_CH_MIGRATION_TRANSPORT_MODE_LOCAL;
    }

    return 0;
}

int
chMonitorJSONGetMigrationStatsReply(virCHMonitor *mon,
                                    chMigrationProgress *progress)
{
    g_autoptr(virJSONValue) response = NULL;

    // Unlocked access as the migration might still be going on.
    if (virCHMonitorGet(mon, URL_VM_MIGRATION_PROGRESS, &response, false) != 0) {
        return -1;
    }

    if (!response) {
        // API returns `OK 200: "null"` when no migration was dispatched yet.
        DBG("No migration progress available");
        return -1;
    }

    return chMigrationParseProgress(response, progress);
}

int
virCHMonitorMigrationCancel(virCHMonitor *mon) {
    int responseCode = virCHMonitorRequest(mon, URL_VM_MIGRATION_CANCEL, NULL, "PUT", false, true).code;

    return (responseCode == 200 || responseCode == 204) ? 0 : -1;
}
