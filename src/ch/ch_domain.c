/*
 * Copyright Intel Corp. 2020-2021
 *
 * ch_domain.c: Domain manager functions for Cloud-Hypervisor driver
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

#include "ch_domain.h"
#include "viralloc.h"
#include "domain_driver.h"
#include "domain_validate.h"
#include "virchrdev.h"
#include "virlog.h"
#include "virtime.h"
#include "virsystemd.h"
#include "datatypes.h"
#include "ch_pci_addr.h"

#define VIR_FROM_THIS VIR_FROM_CH

VIR_LOG_INIT("ch.ch_domain");

int
virCHDomainJobGetTimeElapsed(virDomainJobObj *job, unsigned long long *timeElapsed)
{
    unsigned long long now;

    if (!job->started)
        return 0;

    if (virTimeMillisNow(&now) < 0)
        return -1;

    if (now < job->started) {
        job->started = 0;
        return 0;
    }

    *timeElapsed = now - job->started;
    return 0;
}

void
virCHDomainRemoveInactive(virCHDriver *driver,
                          virDomainObj *vm)
{
    if (!vm->persistent) {
        virDomainObjListRemove(driver->domains, vm);
    }
}

static void *
virCHDomainObjPrivateAlloc(void *opaque)
{
    virCHDomainObjPrivate *priv;

    priv = g_new0(virCHDomainObjPrivate, 1);

    if (!(priv->chrdevs = virChrdevAlloc())) {
        g_free(priv);
        return NULL;
    }
    if (virMutexInit(&priv->migrationStatsMutex) < 0) {
        virChrdevFree(priv->chrdevs);
        g_free(priv);
        return NULL;
    }
    priv->driver = opaque;

    return priv;
}

/**
 * Releases the incoming migration state that chDomainMigratePrepare3()
 * allocated in priv->args, if any. The receive thread must not use it
 * anymore.
 */
void
virCHDomainMigrationDstFreeArgs(virCHDomainObjPrivate *priv)
{
    chMigrationDstArgs *args = priv->args;

    if (!args)
        return;

    if (virPortAllocatorRelease(args->port) < 0) {
        DBG("Could not release migration port");
    } else {
        DBG("Released migration port %d", args->port);
    }

    virMutexDestroy(&args->mutex);

    if (virCondDestroy(&args->cond) < 0) {
        DBG("Failed to destroy migration condition variable");
    }

    VIR_FREE(args->tcp_serial_url);
    virJSONValueFree(args->cells);
    VIR_FREE(priv->args);
}

static void
virCHDomainObjPrivateFree(void *data)
{
    virCHDomainObjPrivate *priv = data;

    g_clear_pointer(&priv->pciAddrSet, virDomainPCIAddressSetFree);
    virChrdevFree(priv->chrdevs);
    g_free(priv->machineName);
    virBitmapFree(priv->autoCpuset);
    virBitmapFree(priv->autoNodeset);
    virCgroupFree(priv->cgroup);
    virMutexDestroy(&priv->migrationStatsMutex);
    /* An incoming migration whose finish phase never ran, e.g. because the
     * daemon shuts down in between, still owns its args. */
    virCHDomainMigrationDstFreeArgs(priv);
    g_free(priv->migrationDstReceiveThr);
    g_free(priv->pidfile);
    g_free(priv);
}

static int
virCHDomainDefPostParseBasic(virDomainDef *def,
                             void *opaque G_GNUC_UNUSED)
{
    /* check for emulator and create a default one if needed */
    if (!def->emulator) {
        if (!(def->emulator = g_find_program_in_path(CH_CMD))) {
            virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                           _("No emulator found for cloud-hypervisor"));
            return 1;
        }
    }

    return 0;
}

static virClass *virCHDomainVcpuPrivateClass;

static void
virCHDomainVcpuPrivateDispose(void *obj G_GNUC_UNUSED)
{
}

static int
virCHDomainVcpuPrivateOnceInit(void)
{
    if (!VIR_CLASS_NEW(virCHDomainVcpuPrivate, virClassForObject()))
        return -1;

    return 0;
}

VIR_ONCE_GLOBAL_INIT(virCHDomainVcpuPrivate);

static virObject *
virCHDomainVcpuPrivateNew(void)
{
    virCHDomainVcpuPrivate *priv;

    if (virCHDomainVcpuPrivateInitialize() < 0)
        return NULL;

    if (!(priv = virObjectNew(virCHDomainVcpuPrivateClass)))
        return NULL;

    return (virObject *) priv;
}

/**
 * Initializes the Array of virDomainRNGDef with a default device.
 * CHV creates a default RNG device if none is present, so we do the same add one to the configuration.
 * The default as of writing this code is as follows:
 *  - random with path /dev/urandom
 *  - no iommu
 *  - no bdf, but we assign one as we want libvirt and CHV to be in sync
 *
 * returns 0 on success, -1 otherwise
 */
static int virCHDomainDefAddImplicitRng(virDomainRNGDef ***deviceDefs) {
    int ret = -1;
    char* rng_source_file = g_strdup("/dev/urandom");
    char* rng_device_alias = g_strdup("implicit-rng-device");
    virDomainDeviceInfo implicit_rng_device_info = {
        .alias = NULL,
        .type = VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI,
        .pciConnectFlags = VIR_PCI_CONNECT_TYPE_PCI_DEVICE | VIR_PCI_CONNECT_HOTPLUGGABLE,
    };
    virDomainRNGDef* implicit_rng_device = g_new0 (virDomainRNGDef, 1);

    if (!implicit_rng_device) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
            _("Failed to allocate memory for implicit RNG device!"));
        goto cleanup;
    }

    // Create the default RNG device
    implicit_rng_device->model = VIR_DOMAIN_RNG_MODEL_VIRTIO;
    implicit_rng_device->backend = VIR_DOMAIN_RNG_BACKEND_RANDOM;
    implicit_rng_device->info = implicit_rng_device_info;
    implicit_rng_device->source.file = g_steal_pointer(&rng_source_file);
    implicit_rng_device->info.alias = g_steal_pointer(&rng_device_alias);
    // All well so far, now we add it to the configuration by allocating the list and adding the device to its head
    *deviceDefs = g_malloc0(sizeof(**deviceDefs));
    if (!deviceDefs) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
            _("Failed to allocate memory for RNG device list when creating implicit RNG device!"));
        goto cleanup;
    }
    (*deviceDefs)[0] = g_steal_pointer(&implicit_rng_device);
    ret = 0;

    cleanup:
    if(NULL != rng_source_file)
        g_free(rng_source_file);
    if(NULL != rng_device_alias)
        g_free(rng_device_alias);
    if(NULL != implicit_rng_device)
        g_free(implicit_rng_device);

    return ret;
}

static int
virCHDomainDefPostParse(virDomainDef *def,
                        unsigned int parseFlags G_GNUC_UNUSED,
                        void *opaque,
                        void *parseOpaque G_GNUC_UNUSED)
{
    virCHDriver *driver = opaque;
    g_autoptr(virCaps) caps = virCHDriverGetCapabilities(driver, false);

    if (!caps)
        return -1;

    if (!virCapabilitiesDomainSupported(caps, def->os.type,
                                        def->os.arch,
                                        def->virtType,
                                        true))
        return -1;

    if (def->nrngs == 0) {
        virCHDomainDefAddImplicitRng(&def->rngs);
        def->nrngs = 1;
    }

    return 0;
}

virDomainXMLPrivateDataCallbacks virCHDriverPrivateDataCallbacks = {
    .alloc = virCHDomainObjPrivateAlloc,
    .free = virCHDomainObjPrivateFree,
    .vcpuNew = virCHDomainVcpuPrivateNew,
};

static int
chValidateDomainDeviceDef(const virDomainDeviceDef *dev,
                          const virDomainDef *def,
                          void *opaque,
                          void *parseOpaque G_GNUC_UNUSED)
{
    virCHDriver *driver = opaque;
    switch (dev->type) {
    case VIR_DOMAIN_DEVICE_DISK:
    case VIR_DOMAIN_DEVICE_NET:
    case VIR_DOMAIN_DEVICE_MEMORY:
    case VIR_DOMAIN_DEVICE_VSOCK:
    case VIR_DOMAIN_DEVICE_CONTROLLER:
    case VIR_DOMAIN_DEVICE_CHR:
    case VIR_DOMAIN_DEVICE_HOSTDEV:
    case VIR_DOMAIN_DEVICE_RNG:
        break;

    case VIR_DOMAIN_DEVICE_LEASE:
    case VIR_DOMAIN_DEVICE_FS:
    case VIR_DOMAIN_DEVICE_INPUT:
    case VIR_DOMAIN_DEVICE_SOUND:
    case VIR_DOMAIN_DEVICE_VIDEO:
    case VIR_DOMAIN_DEVICE_WATCHDOG:
    case VIR_DOMAIN_DEVICE_GRAPHICS:
    case VIR_DOMAIN_DEVICE_HUB:
    case VIR_DOMAIN_DEVICE_REDIRDEV:
    case VIR_DOMAIN_DEVICE_SMARTCARD:
    case VIR_DOMAIN_DEVICE_MEMBALLOON:
    case VIR_DOMAIN_DEVICE_NVRAM:
    case VIR_DOMAIN_DEVICE_SHMEM:
    case VIR_DOMAIN_DEVICE_TPM:
    case VIR_DOMAIN_DEVICE_PANIC:
    case VIR_DOMAIN_DEVICE_IOMMU:
    case VIR_DOMAIN_DEVICE_AUDIO:
    case VIR_DOMAIN_DEVICE_CRYPTO:
    case VIR_DOMAIN_DEVICE_PSTORE:
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED,
                       _("Cloud-Hypervisor doesn't support '%1$s' device"),
                       virDomainDeviceTypeToString(dev->type));
        return -1;

    case VIR_DOMAIN_DEVICE_NONE:
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("unexpected VIR_DOMAIN_DEVICE_NONE"));
        return -1;

    case VIR_DOMAIN_DEVICE_LAST:
    default:
        virReportEnumRangeError(virDomainDeviceType, dev->type);
        return -1;
    }

    if (!virBitmapIsBitSet(driver->chCaps, CH_SERIAL_CONSOLE_IN_PARALLEL)) {
        if ((def->nconsoles &&
             def->consoles[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY) &&
            (def->nserials &&
             def->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY)) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("Only a single console or serial can be configured for this domain"));
            return -1;
        }
    }

    if (def->nconsoles > 1) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Only a single console can be configured for this domain"));
        return -1;
    }

    if (def->nrngs > 1) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Only a single RNG device can be configured for this domain"));
        return -1;
    }

    if (def->nserials > 1) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Only a single serial can be configured for this domain"));
        return -1;
    }

    if (def->nconsoles && def->consoles[0]->source->type != VIR_DOMAIN_CHR_TYPE_PTY) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Console only works in PTY mode"));
        return -1;
    }

    if (def->nserials) {
        if (def->serials[0]->source->type != VIR_DOMAIN_CHR_TYPE_PTY &&
            def->serials[0]->source->type != VIR_DOMAIN_CHR_TYPE_UNIX &&
            def->serials[0]->source->type != VIR_DOMAIN_CHR_TYPE_TCP &&
            def->serials[0]->source->type != VIR_DOMAIN_CHR_TYPE_FILE) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("Serial only works in UNIX/TCP/PTY or file modes"));
            return -1;
        }
        if (!virBitmapIsBitSet(driver->chCaps, CH_SOCKET_BACKEND_SERIAL_PORT) &&
            def->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_UNIX) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("Unix Socket backend is not supported by this version of ch."));
            return -1;
        }
    }

    return 0;
}

void
virCHDomainRefreshThreadInfo(virDomainObj *vm)
{
    unsigned int maxvcpus = virDomainDefGetVcpusMax(vm->def);
    virCHMonitorThreadInfo *info = NULL;
    size_t nthreads;
    size_t ncpus = 0;
    size_t i;

    nthreads = virCHMonitorGetThreadInfo(virCHDomainGetMonitor(vm),
                                         true, &info);

    for (i = 0; i < nthreads; i++) {
        virCHDomainVcpuPrivate *vcpupriv;
        virDomainVcpuDef *vcpu;
        virCHMonitorCPUInfo *vcpuInfo;

        if (info[i].type != virCHThreadTypeVcpu)
            continue;

        /* TODO: hotplug support */
        vcpuInfo = &info[i].vcpuInfo;

        if ((vcpu = virDomainDefGetVcpu(vm->def, vcpuInfo->cpuid))) {
            vcpupriv = CH_DOMAIN_VCPU_PRIVATE(vcpu);
            vcpupriv->tid = vcpuInfo->tid;
            ncpus++;
        } else {
            VIR_WARN("vcpu '%d' reported by hypervisor but not found in definition",
                     vcpuInfo->cpuid);
        }
    }

    /* TODO: Remove the warning when hotplug is implemented.*/
    if (ncpus != maxvcpus)
        VIR_WARN("Mismatch in the number of cpus, expected: %u, actual: %zu",
                 maxvcpus, ncpus);
}

static int
chDomainDefAssignAddresses(virDomainDef *def,
                             unsigned int parseFlags G_GNUC_UNUSED,
                             void *opaque G_GNUC_UNUSED,
                             void *parseOpaque G_GNUC_UNUSED)
{
    return chAssignPciAddresses(def, NULL);
}

virDomainDefParserConfig virCHDriverDomainDefParserConfig = {
    .domainPostParseBasicCallback = virCHDomainDefPostParseBasic,
    .domainPostParseCallback = virCHDomainDefPostParse,
    .deviceValidateCallback = chValidateDomainDeviceDef,
    .assignAddressesCallback = chDomainDefAssignAddresses,
    .features = VIR_DOMAIN_DEF_FEATURE_NO_STUB_CONSOLE |
                VIR_DOMAIN_DEF_FEATURE_USER_ALIAS,
};

virCHMonitor *
virCHDomainGetMonitor(virDomainObj *vm)
{
    return CH_DOMAIN_PRIVATE(vm)->monitor;
}

pid_t
virCHDomainGetVcpuPid(virDomainObj *vm,
                      unsigned int vcpuid)
{
    virDomainVcpuDef *vcpu = virDomainDefGetVcpu(vm->def, vcpuid);

    return CH_DOMAIN_VCPU_PRIVATE(vcpu)->tid;
}

bool
virCHDomainHasVcpuPids(virDomainObj *vm)
{
    size_t i;
    size_t maxvcpus = virDomainDefGetVcpusMax(vm->def);
    virDomainVcpuDef *vcpu;

    for (i = 0; i < maxvcpus; i++) {
        vcpu = virDomainDefGetVcpu(vm->def, i);

        if (CH_DOMAIN_VCPU_PRIVATE(vcpu)->tid > 0)
            return true;
    }

    return false;
}

char *
virCHDomainGetMachineName(virDomainObj *vm)
{
    virCHDomainObjPrivate *priv = CH_DOMAIN_PRIVATE(vm);
    virCHDriver *driver = priv->driver;
    char *ret = NULL;

    if (vm->pid != 0) {
        ret = virSystemdGetMachineNameByPID(vm->pid);
        if (!ret)
            virResetLastError();
    }

    if (!ret)
        ret = virDomainDriverGenerateMachineName("ch",
                                                 NULL,
                                                 vm->def->id, vm->def->name,
                                                 driver->privileged);

    return ret;
}

/**
 * virCHDomainObjFromDomain:
 * @domain: Domain pointer that has to be looked up
 *
 * This function looks up @domain and returns the appropriate virDomainObjPtr
 * that has to be released by calling virDomainObjEndAPI().
 *
 * Returns the domain object with incremented reference counter which is locked
 * on success, NULL otherwise.
 */
virDomainObj *
virCHDomainObjFromDomain(virDomainPtr domain)
{
    virDomainObj *vm;
    virCHDriver *driver = domain->conn->privateData;
    char uuidstr[VIR_UUID_STRING_BUFLEN];

    vm = virDomainObjListFindByUUID(driver->domains, domain->uuid);
    if (!vm) {
        virUUIDFormat(domain->uuid, uuidstr);
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching uuid '%1$s' (%2$s)"),
                       uuidstr, domain->name);
        return NULL;
    }

    return vm;
}

int
virCHDomainValidateActualNetDef(virDomainNetDef *net)
{
    virDomainNetType actualType = virDomainNetGetActualType(net);

    /* hypervisor-agnostic validation */
    if (virDomainActualNetDefValidate(net) < 0)
        return -1;

    /* CH specific validation */
    switch (actualType) {
    case VIR_DOMAIN_NET_TYPE_ETHERNET:
        if (net->guestIP.nips > 1) {
            virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                           _("ethernet type supports a single guest ip"));
            return -1;
        }
        break;
    case VIR_DOMAIN_NET_TYPE_VHOSTUSER:
    case VIR_DOMAIN_NET_TYPE_BRIDGE:
    case VIR_DOMAIN_NET_TYPE_NETWORK:
    case VIR_DOMAIN_NET_TYPE_DIRECT:
    case VIR_DOMAIN_NET_TYPE_USER:
    case VIR_DOMAIN_NET_TYPE_SERVER:
    case VIR_DOMAIN_NET_TYPE_CLIENT:
    case VIR_DOMAIN_NET_TYPE_MCAST:
    case VIR_DOMAIN_NET_TYPE_INTERNAL:
    case VIR_DOMAIN_NET_TYPE_HOSTDEV:
    case VIR_DOMAIN_NET_TYPE_UDP:
    case VIR_DOMAIN_NET_TYPE_VDPA:
    case VIR_DOMAIN_NET_TYPE_NULL:
    case VIR_DOMAIN_NET_TYPE_VDS:
    case VIR_DOMAIN_NET_TYPE_LAST:
    default:
        break;
    }

    return 0;
}

int
chDomainMigrationJobDataToParams(chMigrationProgress *progress,
                                 virDomainJobOperation operation,
                                 int *type,
                                 virTypedParameterPtr *params,
                                 int *nparams)
{
    virTypedParameterPtr par = NULL;
    int int_tmp = 0;
    int npar = 0;
    int maxpar = 0;
    unsigned long long now = 0;

    if (virTypedParamsAddInt(&par, &npar, &maxpar,
                             VIR_DOMAIN_JOB_OPERATION,
                             operation) < 0) {
        goto error;
    }

    ignore_value(virTimeMillisNow(&now));
    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_TIME_ELAPSED,
                            now - progress->timestamp_begin_ms) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_DOWNTIME,
                            progress->downtime_configured_ms) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_DOWNTIME_NET,
                            progress->downtime_estimated_ms) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_DATA_TOTAL,
                            progress->memory_transmission_info.memory_bytes_total) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_DATA_PROCESSED,
                            progress->memory_transmission_info.memory_bytes_transmitted) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_DATA_REMAINING,
                            progress->memory_transmission_info.memory_bytes_remaining_iteration) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_TOTAL,
                            // TODO unsure what ths right things is here
                            progress->memory_transmission_info.memory_bytes_total) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_PROCESSED,
                            // TODO unsure what ths right things is here
                            progress->memory_transmission_info.memory_bytes_transmitted) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_REMAINING,
                            // TODO unsure what ths right things is here
                            progress->memory_transmission_info.memory_bytes_remaining_iteration) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_PAGE_SIZE,
                            4096) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_BPS,
                            progress->memory_transmission_info.memory_transmission_bps) < 0) {
        goto error;
    }

    int_tmp = progress->vcpu_throttle_percent;
    if (virTypedParamsAddInt(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_AUTO_CONVERGE_THROTTLE,
                            int_tmp) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_ITERATION,
                            progress->memory_transmission_info.memory_iteration) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_DIRTY_RATE,
                             progress->memory_transmission_info.memory_dirty_rate_pps) < 0) {
        goto error;
    }

    if (virTypedParamsAddULLong(&par, &npar, &maxpar,
                            VIR_DOMAIN_JOB_MEMORY_CONSTANT,
                            progress->memory_transmission_info.memory_pages_constant_count) < 0) {
        goto error;
    }

    *type = virDomainJobStatusToType(VIR_DOMAIN_JOB_STATUS_MIGRATING);
    *params = par;
    *nparams = npar;

    return 0;

error:
    virTypedParamsFree(par, npar);
    return -1;
}
