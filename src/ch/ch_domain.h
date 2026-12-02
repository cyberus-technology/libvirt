/*
 * Copyright Intel Corp. 2020-2021
 *
 * ch_domain.h: header file for domain manager's Cloud-Hypervisor driver functions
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

#pragma once

#include "ch_conf.h"
#include "ch_monitor.h"
#include "virchrdev.h"
#include "vircgroup.h"
#include "virdomainjob.h"
#include "virthread.h"
#include "domain_addr.h"

typedef struct _chMigrationDstArgs chMigrationDstArgs;

typedef struct _virCHDomainObjPrivate virCHDomainObjPrivate;
struct _virCHDomainObjPrivate {
    virChrdevs *chrdevs;
    virCHDriver *driver;
    virCHMonitor *monitor;
    virThread *migrationDstReceiveThr;
    chMigrationDstArgs *args;
    char *machineName;
    virBitmap *autoCpuset;
    virBitmap *autoNodeset;
    virCgroup *cgroup;
    char *pidfile;

    /* Indicates a shutdown for this domain was already done. Used to
     * synchronize shutdowns triggered via the API and shutdowns triggered by
     * events.
     */
    int shutdown_done;
    /* Set when the management layer requested a shutdown or destroy. The
     * Cloud Hypervisor vm:shutdown event looks the same for host- and
     * guest-initiated shutdowns, so this bool tracks the initiator to
     * report the correct event detail (HOST vs GUEST). Cleared after
     * shutdown event emit, reboot, failed power button press and failed
     * VMM shutdown.
     */
    bool shutdownInitiatedByHost;
    /* Reason for the next CH-initiated resume, consumed by the vm:resumed
     * handler.
     */
    virDomainRunningReason runningReason;
    virDomainPCIAddressSet *pciAddrSet;

    /**
     * Migration stats are shared between the thread handling the migration on
     * the sending side and threads trying to obtain the migration stats via
     * 'virsh domjobinfo'.
     */
    virMutex migrationStatsMutex;
    chMigrationProgress migrationStats;
};

struct _chMigrationDstArgs {
    unsigned int port;
    virCHDomainObjPrivate *priv;
    virCHDriver *driver;
    virMutex mutex;
    virCond cond;
    volatile bool success;
    char *tcp_serial_url;
    bool use_tls;
    virJSONValue *cells;
};

#define CH_DOMAIN_PRIVATE(vm) \
    ((virCHDomainObjPrivate*)(vm)->privateData)

virCHMonitor *virCHDomainGetMonitor(virDomainObj *vm);

void
virCHDomainMigrationDstFreeArgs(virCHDomainObjPrivate *priv);

typedef struct _virCHDomainVcpuPrivate virCHDomainVcpuPrivate;
struct _virCHDomainVcpuPrivate {
    virObject parent;

    pid_t tid; /* vcpu thread id */
    virTristateBool halted;
};

typedef enum {
    CH_PROCESS_EVENT_MONITOR_EOF,
    CH_PROCESS_EVENT_LAST
} chProcessEventType;

struct chProcessEvent {
    virDomainObj *vm;
    chProcessEventType eventType;
    int action;
    int status;
    void *data;
};

#define CH_DOMAIN_VCPU_PRIVATE(vcpu) \
    ((virCHDomainVcpuPrivate *) (vcpu)->privateData)

extern virDomainXMLPrivateDataCallbacks virCHDriverPrivateDataCallbacks;
extern virDomainDefParserConfig virCHDriverDomainDefParserConfig;

void
virCHDomainRemoveInactive(virCHDriver *driver,
                          virDomainObj *vm);

void
virCHDomainRefreshThreadInfo(virDomainObj *vm);

pid_t
virCHDomainGetVcpuPid(virDomainObj *vm,
                      unsigned int vcpuid);
bool
virCHDomainHasVcpuPids(virDomainObj *vm);

char *
virCHDomainGetMachineName(virDomainObj *vm);

virDomainObj *
virCHDomainObjFromDomain(virDomainPtr domain);

int
virCHDomainValidateActualNetDef(virDomainNetDef *net);

int
virCHDomainJobGetTimeElapsed(virDomainJobObj *job,
                             unsigned long long *timeElapsed);

int
chDomainMigrationJobDataToParams(chMigrationProgress *progress,
                                 virDomainJobOperation operation,
                                 int *type,
                                 virTypedParameterPtr *params,
                                 int *nparams);
