/*
 * Copyright Intel Corp. 2020-2021
 *
 * ch_driver.c: Core Cloud-Hypervisor driver functions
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
#include <fcntl.h>

#include "ch_alias.h"
#include "ch_capabilities.h"
#include "ch_conf.h"
#include "ch_domain.h"
#include "ch_driver.h"
#include "ch_events.h"
#include "ch_migration_cookie.h"
#include "ch_monitor.h"
#include "ch_pci_addr.h"
#include "ch_process.h"
#include "domain_capabilities.h"
#include "domain_cgroup.h"
#include "domain_conf.h"
#include "domain_event.h"
#include "domain_interface.h"
#include "domain_validate.h"
#include "domain_postparse.h"
#include "datatypes.h"
#include "driver.h"
#include "libvirt/libvirt.h"
#include "numa_conf.h"
#include "storage_file/storage_file_probe.h"
#include "storage_file/storage_source.h"
#include "storage_source.h"
#include "viralloc.h"
#include "viraccessapicheck.h"
#include "virbitmap.h"
#include "virchrdev.h"
#include "virconftypes.h"
#include "virerror.h"
#include "virjson.h"
#include "virinhibitor.h"
#include "virlog.h"
#include "virnetdevtap.h"
#include "virobject.h"
#include "virfile.h"
#include "virpidfile.h"
#include "virprocess.h"
#include "virtypedparam.h"
#include "virutil.h"
#include "viruuid.h"
#include "virnuma.h"
#include "virhostmem.h"
#include "virprocess.h"

#include "util/virportallocator.h"

#define VIR_FROM_THIS VIR_FROM_CH

VIR_LOG_INIT("ch.ch_driver");

virCHDriver *ch_driver = NULL;

static int chDomainObjUnrefMonitor(virDomainObj *vm, void *opaque);
static int chDomainBlockJobRefresh(virDomainObj *vm,
                                   virDomainDiskDef *disk,
                                   virDomainBlockJobInfoPtr info);

/**
 * Cloud Hypervisor does not yet support to list all available CPU profiles. We
 * maintain a hardcoded list here for now.
*/
static const char *cpu_models[] = {
    "cascade-lake",
    "sapphire-rapids",
    "granite-rapids",
};

/* Functions */
static bool
chDomainDiskBlockJobIsActive(virDomainDiskDef *disk)
{
    return disk->mirror != NULL;
}


static bool
chDomainHasBlockjob(virDomainObj *vm)
{
    size_t i;

    for (i = 0; i < vm->def->ndisks; i++) {
        if (vm->def->disks[i]->mirror)
            return true;
    }

    return false;
}


static int
chConnectURIProbe(char **uri)
{
    if (ch_driver == NULL)
        return 0;

    *uri = g_strdup("ch:///system");
    return 1;
}

static virDrvOpenStatus chConnectOpen(virConnectPtr conn,
                                      virConnectAuthPtr auth G_GNUC_UNUSED,
                                      virConf *conf G_GNUC_UNUSED,
                                      unsigned int flags)
{
    virCheckFlags(VIR_CONNECT_RO, VIR_DRV_OPEN_ERROR);

    /* URI was good, but driver isn't active */
    if (ch_driver == NULL) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       "%s", _("Cloud-Hypervisor state driver is not active"));
        return VIR_DRV_OPEN_ERROR;
    }

    if (virConnectOpenEnsureACL(conn) < 0)
        return VIR_DRV_OPEN_ERROR;

    conn->privateData = ch_driver;

    return VIR_DRV_OPEN_SUCCESS;
}

static int chConnectClose(virConnectPtr conn)
{
    conn->privateData = NULL;
    return 0;
}

static const char *chConnectGetType(virConnectPtr conn)
{
    if (virConnectGetTypeEnsureACL(conn) < 0)
        return NULL;

    return "CH";
}

static int chConnectGetVersion(virConnectPtr conn,
                               unsigned long *version)
{
    virCHDriver *driver = conn->privateData;

    if (virConnectGetVersionEnsureACL(conn) < 0)
        return -1;

    *version = driver->version;
    return 0;
}

static char *chConnectGetHostname(virConnectPtr conn)
{
    if (virConnectGetHostnameEnsureACL(conn) < 0)
        return NULL;

    return virGetHostname();
}

static int chConnectNumOfDomains(virConnectPtr conn)
{
    virCHDriver *driver = conn->privateData;

    if (virConnectNumOfDomainsEnsureACL(conn) < 0)
        return -1;

    return virDomainObjListNumOfDomains(driver->domains, true,
                                        virConnectNumOfDomainsCheckACL, conn);
}

static int chConnectListDomains(virConnectPtr conn, int *ids, int nids)
{
    virCHDriver *driver = conn->privateData;

    if (virConnectListDomainsEnsureACL(conn) < 0)
        return -1;

    return virDomainObjListGetActiveIDs(driver->domains, ids, nids,
                                     virConnectListDomainsCheckACL, conn);
}

static int
chConnectListAllDomains(virConnectPtr conn,
                        virDomainPtr **domains,
                        unsigned int flags)
{
    virCHDriver *driver = conn->privateData;

    virCheckFlags(VIR_CONNECT_LIST_DOMAINS_FILTERS_ALL, -1);

    if (virConnectListAllDomainsEnsureACL(conn) < 0)
        return -1;

    return virDomainObjListExport(driver->domains, conn, domains,
                                 virConnectListAllDomainsCheckACL, flags);
}

static int chNodeGetInfo(virConnectPtr conn,
                         virNodeInfoPtr nodeinfo)
{
    if (virNodeGetInfoEnsureACL(conn) < 0)
        return -1;

    return virCapabilitiesGetNodeInfo(nodeinfo);
}

static char *chConnectGetCapabilities(virConnectPtr conn)
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virCaps) caps = NULL;
    char *xml;

    if (virConnectGetCapabilitiesEnsureACL(conn) < 0)
        return NULL;

    if (!(caps = virCHDriverGetCapabilities(driver, true)))
        return NULL;

    xml = virCapabilitiesFormatXML(caps);

    return xml;
}

static char *
chDomainManagedSavePath(virCHDriver *driver, virDomainObj *vm)
{
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    return g_strdup_printf("%s/%s.save", cfg->saveDir, vm->def->name);
}


/**
 * chDomainCreateXML:
 * @conn: pointer to connection
 * @xml: XML definition of domain
 * @flags: bitwise-OR of supported virDomainCreateFlags
 *
 * Creates a domain based on xml and starts it
 *
 * Returns a new domain object or NULL in case of failure.
 */
static virDomainPtr
chDomainCreateXML(virConnectPtr conn,
                  const char *xml,
                  unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virDomainDef) vmdef = NULL;
    virDomainObj *vm = NULL;
    virDomainPtr dom = NULL;
    unsigned int parse_flags = VIR_DOMAIN_DEF_PARSE_INACTIVE;
    g_autofree char *managed_save_path = NULL;
    g_autoptr(virCHDriverConfig) cfg = NULL;

    cfg = virCHDriverGetConfig(driver);

    virCheckFlags(VIR_DOMAIN_START_VALIDATE, NULL);

    if (flags & VIR_DOMAIN_START_VALIDATE)
        parse_flags |= VIR_DOMAIN_DEF_PARSE_VALIDATE_SCHEMA;

    /* Avoid parsing the whole domain definition for ACL checks */
    if (!(vmdef = virDomainDefIDsParseString(xml, driver->xmlopt, parse_flags)))
        return NULL;

    if (virDomainCreateXMLEnsureACL(conn, vmdef) < 0)
        return NULL;

    g_clear_pointer(&vmdef, virDomainDefFree);

    if ((vmdef = virDomainDefParseString(xml, driver->xmlopt,
                                         NULL, parse_flags)) == NULL)
        goto cleanup;

    if (!(vm = virDomainObjListAdd(driver->domains,
                                   &vmdef,
                                   driver->xmlopt,
                                   VIR_DOMAIN_OBJ_LIST_ADD_LIVE |
                                       VIR_DOMAIN_OBJ_LIST_ADD_CHECK_LIVE,
                                   NULL)))
        goto cleanup;

    DBG("creating domain: name=%s,title=%s", vm->def->name, vm->def->title);

    /* cleanup if there's any stale managedsave dir */
    managed_save_path = chDomainManagedSavePath(driver, vm);
    if (virFileDeleteTree(managed_save_path) < 0) {
        virReportSystemError(errno,
                             _("Failed to cleanup stale managed save dir '%1$s'"),
                             managed_save_path);
        goto cleanup;
    }

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virCHProcessStart(driver, vm, VIR_DOMAIN_RUNNING_BOOTED) < 0)
        goto endjob;

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    dom = virGetDomain(conn, vm->def->name, vm->def->uuid, vm->def->id);

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    if (vm && !dom) {
        virCHDomainRemoveInactive(driver, vm);
    }
    virDomainObjEndAPI(&vm);
    return dom;
}

/**
 * Helpful debug info to see which libvirt version is active from the log.
 */
static void print_chv_info(void) {
    unsigned long includeVersion;
    unsigned int major;
    unsigned int minor;
    unsigned int rel;

    includeVersion = LIBVIR_VERSION_NUMBER;
    major = includeVersion / 1000000;
    includeVersion %= 1000000;
    minor = includeVersion / 1000;
    rel = includeVersion % 1000;

    VIR_WARN("Cloud Hypervisor driver with the patches of Cyberus Technology");
    VIR_WARN("  libvirt     : %d.%d.%d", major, minor, rel);
    VIR_WARN("  commit hash : " COMMIT_HASH);
}

static int
chDomainCreateWithFlags(virDomainPtr dom, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virCHDomainObjPrivate *priv;
    g_autofree char *managed_save_path = NULL;
    int ret = -1;
    g_autoptr(virCHDriverConfig) cfg = NULL;

    print_chv_info();

    cfg = virCHDriverGetConfig(driver);

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("creating domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainCreateWithFlagsEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (vm->hasManagedSave) {
        priv = vm->privateData;
        managed_save_path = chDomainManagedSavePath(driver, vm);
        if (virCHProcessStartRestore(driver, vm, managed_save_path) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("failed to restore domain from managed save"));
            goto endjob;
        }
        if (virCHMonitorResumeVM(priv->monitor) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("failed to resume domain after restore from managed save"));
            goto endjob;
        }
        virDomainObjSetState(vm, VIR_DOMAIN_RUNNING, VIR_DOMAIN_RUNNING_RESTORED);
        /* cleanup the save dir after restore */
        if (virFileDeleteTree(managed_save_path) < 0) {
            virReportSystemError(errno,
                                 _("Failed to remove managed save path '%1$s'"),
                                 managed_save_path);
            goto endjob;
        }
        vm->hasManagedSave = false;
        ret = 0;
    } else {
        ret = virCHProcessStart(driver, vm, VIR_DOMAIN_RUNNING_BOOTED);
    }

    if (ret != 0) {
        goto endjob;
    }

    if (ret == 0) {
        virObjectEvent *event;

        event = virDomainEventLifecycleNewFromObj(vm,
                                                  VIR_DOMAIN_EVENT_STARTED,
                                                  VIR_DOMAIN_EVENT_STARTED_BOOTED);
        virObjectEventStateQueue(driver->domainEventState, event);
    }

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainGetJobInfo(virDomainPtr domain, virDomainJobInfoPtr info)
{
    virDomainObj *vm;
    int ret = -1;
    unsigned long long timeElapsed = 0;

    memset(info, 0, sizeof(*info));

    if (!(vm = virCHDomainObjFromDomain(domain)))
        goto cleanup;

    if (virDomainGetJobInfoEnsureACL(domain->conn, vm->def) < 0)
        goto cleanup;

    if (!vm->job->active) {
        info->type = VIR_DOMAIN_JOB_NONE;
        ret = 0;
        goto cleanup;
    }

    if (virCHDomainJobGetTimeElapsed(vm->job, &timeElapsed) < 0)
        goto cleanup;

    info->type = VIR_DOMAIN_JOB_UNBOUNDED;
    info->timeElapsed = timeElapsed;
    ret = 0;

cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

/**
 * Set out parameter so that no job statistics are reported.
 */
static void chSetNoJobStats(int *type,
                            virTypedParameterPtr *params,
                            int *nparams)
{
    *type = VIR_DOMAIN_JOB_NONE;
    *params = NULL;
    *nparams = 0;
}

static int
chDomainGetJobStats(virDomainPtr dom,
                    int *type,
                    virTypedParameterPtr *params,
                    int *nparams,
                    unsigned int flags)
{
    virDomainObj *vm;
    virCHDomainObjPrivate *priv = NULL;
    int ret = -1;
    int maxparams = 0;
    unsigned long long timeElapsed = 0;
    bool completed = !!(flags & VIR_DOMAIN_JOB_STATS_COMPLETED);
    bool keep_completed = !!(flags & VIR_DOMAIN_JOB_STATS_KEEP_COMPLETED);

    virCheckFlags(VIR_DOMAIN_JOB_STATS_COMPLETED |
                  VIR_DOMAIN_JOB_STATS_KEEP_COMPLETED, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetJobStatsEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    priv = vm->privateData;

    // If the user wants to retrieve the data of a completed job and there is
    // no job running anymore, return the last available data.
    if (completed && !vm->job->current) {
        VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
            if (priv->migrationStats.state != VIR_CH_MIGRATION_PROGRESS_STATE_INVALID) {
                ret = chDomainMigrationJobDataToParams(&priv->migrationStats,
                                                       VIR_DOMAIN_JOB_OPERATION_MIGRATION_OUT,
                                                       type, params, nparams);
            } else {
                chSetNoJobStats(type, params, nparams);
                ret = 0;
            }
        }
        if (!keep_completed) {
            VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
                priv->migrationStats.state = VIR_CH_MIGRATION_PROGRESS_STATE_INVALID;
            }
        }
        goto cleanup;
    }

    if (!vm->job->active && vm->job->asyncJob == VIR_ASYNC_JOB_NONE) {
        chSetNoJobStats(type, params, nparams);
        ret = 0;
        goto cleanup;
    }

    if (vm->job->asyncJob == VIR_ASYNC_JOB_MIGRATION_OUT) {
        VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
            ret = chDomainMigrationJobDataToParams(&priv->migrationStats,
                                                   VIR_DOMAIN_JOB_OPERATION_MIGRATION_OUT,
                                                   type, params, nparams);
        }
        goto cleanup;
    }


    /* In libxl we don't have an estimated completion time
     * thus we always set to unbounded and update time
     * for the active job. */
    if (virCHDomainJobGetTimeElapsed(vm->job, &timeElapsed) < 0)
        goto cleanup;

    if (virTypedParamsAddULLong(params, nparams, &maxparams,
                                VIR_DOMAIN_JOB_TIME_ELAPSED,
                                timeElapsed) < 0)
        goto cleanup;

    *type = VIR_DOMAIN_JOB_UNBOUNDED;
    ret = 0;

    cleanup:
       virDomainObjEndAPI(&vm);
    return ret;
}

static bool
chMigrationStillOngoing(virCHDomainObjPrivate *priv)
{
    bool ongoing = false;

    VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
        ongoing = priv->migrationStats.state == VIR_CH_MIGRATION_PROGRESS_STATE_ONGOING;
    }

    return ongoing;
}

static int
chDomainAbortJobMigration(virDomainObj *vm,
                          virCHDomainObjPrivate *priv) {
    bool timed_out = false;
    int elapsed_ms = 0;

    DBG("Trying to cancel migration ... (VM: %s)", vm->def->name);
    if (virCHMonitorMigrationCancel(priv->monitor) < 0) {
        DBG("Failed to cancel migration (VM: %s)", vm->def->name);
        return -1;
    }
    DBG("Dispatched migration cancellation in cloud-hypervisor (VM: %s)", vm->def->name);

    DBG("Waiting for migration to be cancelled ... (VM: %s)", vm->def->name);
    while (chMigrationStillOngoing(priv)) {
        const int max_wait_ms = 60 * 1000;
        const int sleep_ms = 100;

        if (elapsed_ms >= max_wait_ms) {
            timed_out = true;
            break;
        }
        /* We are guarded by the job lock that is active during the whole
         * migration procedure. This prevents any modifying API calls to
         * the domain. */
        virObjectUnlock(vm);
        g_usleep(sleep_ms * 1000);
        virObjectLock(vm);
        elapsed_ms += sleep_ms;
    }

    if (timed_out) {
        DBG("Timeout while waiting for migration to be cancelled! (VM: %s)", vm->def->name);
        return -1;
    }

    DBG("Migration job cancelled! (VM: %s)", vm->def->name);
    return 0;
}


static int
chDomainAbortJob(virDomainPtr dom)
{
    virDomainObj *vm;
    virCHDomainObjPrivate *priv = NULL;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainAbortJobEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    priv = vm->privateData;

    if (vm->job->asyncJob == VIR_ASYNC_JOB_MIGRATION_OUT) {
        ret = chDomainAbortJobMigration(vm, priv);
        if (ret < 0) {
            goto cleanup;
        }
        DBG("Successfully cancelled migration job (VM: %s)", vm->def->name);
    } else {
        DBG("No migration job to cancel");
    }

 cleanup:
       virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainCreate(virDomainPtr dom)
{
    return chDomainCreateWithFlags(dom, 0);
}

static virDomainPtr
chDomainDefineXMLFlags(virConnectPtr conn, const char *xml, unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virDomainDef) vmdef = NULL;
    g_autoptr(virDomainDef) oldDef = NULL;
    virDomainObj *vm = NULL;
    virDomainPtr dom = NULL;
    virObjectEvent *event = NULL;
    g_autofree char *managed_save_path = NULL;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    unsigned int parse_flags = VIR_DOMAIN_DEF_PARSE_INACTIVE;

    virCheckFlags(VIR_DOMAIN_DEFINE_VALIDATE, NULL);

    if (flags & VIR_DOMAIN_START_VALIDATE)
        parse_flags |= VIR_DOMAIN_DEF_PARSE_VALIDATE_SCHEMA;

    /* Avoid parsing the whole domain definition for ACL checks */
    if (!(vmdef = virDomainDefIDsParseString(xml, driver->xmlopt, parse_flags)))
        return NULL;

    if (virDomainDefineXMLFlagsEnsureACL(conn, vmdef) < 0)
        return NULL;

    g_clear_pointer(&vmdef, virDomainDefFree);

    if ((vmdef = virDomainDefParseString(xml, driver->xmlopt,
                                         NULL, parse_flags)) == NULL)
        goto cleanup;

    if (virXMLCheckIllegalChars("name", vmdef->name, "\n") < 0)
        goto cleanup;

    if (!(vm = virDomainObjListAdd(driver->domains, &vmdef,
                                   driver->xmlopt,
                                   0, &oldDef)))
        goto cleanup;

    DBG("defining domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainDefSave(vm->newDef ? vm->newDef : vm->def,
                         driver->xmlopt, cfg->configDir) < 0)
        goto cleanup;

    /* cleanup if there's any stale managedsave dir */
    managed_save_path = chDomainManagedSavePath(driver, vm);

    /* Do not delete the saved states if there was a previous definition of that
     * domain. In that case, the saved state is probably to be reused. */
    if (!oldDef && virFileDeleteTree(managed_save_path) < 0) {
        virReportSystemError(errno,
                             _("Failed to cleanup stale managed save dir '%1$s'"),
                             managed_save_path);
        goto cleanup;
    }

    vm->persistent = 1;
    event = virDomainEventLifecycleNewFromObj(vm,
                                              VIR_DOMAIN_EVENT_DEFINED,
                                              !oldDef ?
                                              VIR_DOMAIN_EVENT_DEFINED_ADDED :
                                              VIR_DOMAIN_EVENT_DEFINED_UPDATED);
    dom = virGetDomain(conn, vm->def->name, vm->def->uuid, vm->def->id);

 cleanup:
    virDomainObjEndAPI(&vm);
    virObjectEventStateQueue(driver->domainEventState, event);

    return dom;
}

static virDomainPtr
chDomainDefineXML(virConnectPtr conn, const char *xml)
{
    return chDomainDefineXMLFlags(conn, xml, 0);
}

static int
chDomainUndefineFlags(virDomainPtr dom,
                      unsigned int)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virObjectEvent *event = NULL;
    int ret = -1;
    g_autoptr(virCHDriverConfig) cfg = NULL;

    cfg = virCHDriverGetConfig(driver);

    // causes errors with openstack
    // virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("undefine domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainUndefineFlagsEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (!vm->persistent) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                       "%s", _("Cannot undefine transient domain"));
        goto cleanup;
    }

    if (virDomainDeleteConfig(cfg->configDir, cfg->autostartDir, vm) < 0)
        goto cleanup;

    event = virDomainEventLifecycleNewFromObj(vm,
                                              VIR_DOMAIN_EVENT_UNDEFINED,
                                              VIR_DOMAIN_EVENT_UNDEFINED_REMOVED);

    DBG("Undefining domain '%s'", vm->def->name);

    vm->persistent = 0;
    if (!virDomainObjIsActive(vm)) {
        virCHDomainRemoveInactive(driver, vm);
    }

    ret = 0;

 cleanup:
    virDomainObjEndAPI(&vm);
    virObjectEventStateQueue(driver->domainEventState, event);

    return ret;
}

static int
chDomainUndefine(virDomainPtr dom)
{
    return chDomainUndefineFlags(dom, 0);
}

static int chDomainIsActive(virDomainPtr dom)
{
    virDomainObj *vm;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainIsActiveEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    ret = virDomainObjIsActive(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int chDomainIsPersistent(virDomainPtr dom)
{
    virDomainObj *obj;
    int ret = -1;

    if (!(obj = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainIsPersistentEnsureACL(dom->conn, obj->def) < 0)
        goto cleanup;

    ret = obj->persistent;

 cleanup:
    virDomainObjEndAPI(&obj);
    return ret;
}


static int
chDomainShutdownFlags(virDomainPtr dom,
                      unsigned int flags)
{
    virCHDomainObjPrivate *priv;
    virDomainObj *vm;
    int ret = -1;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    virCHDriver *driver = dom->conn->privateData;

    cfg = virCHDriverGetConfig(driver);

    DBG("chDomainShutdown");
    virCheckFlags(VIR_DOMAIN_SHUTDOWN_ACPI_POWER_BTN, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("shutting down domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainShutdownFlagsEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    priv = vm->privateData;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (virDomainObjGetState(vm, NULL) != VIR_DOMAIN_RUNNING) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("domain is not running"));
        goto endjob;
    }

    priv->shutdownInitiatedByHost = true;
    if (virCHMonitorPowerButton(priv->monitor) < 0) {
        priv->shutdownInitiatedByHost = false;
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("failed to send power button event"));
        goto endjob;
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainShutdown(virDomainPtr dom)
{
    return chDomainShutdownFlags(dom, 0);
}


static int
chDomainReboot(virDomainPtr dom, unsigned int flags)
{
    virCHDomainObjPrivate *priv;
    virDomainObj *vm;
    virDomainState state;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    int ret = -1;

    virCheckFlags(VIR_DOMAIN_REBOOT_ACPI_POWER_BTN, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    priv = vm->privateData;
    cfg = virCHDriverGetConfig(priv->driver);

    if (virDomainRebootEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    state = virDomainObjGetState(vm, NULL);
    if (state != VIR_DOMAIN_RUNNING && state != VIR_DOMAIN_PAUSED) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                       _("only can reboot running/paused domain"));
        goto endjob;
    } else {
        if (virCHMonitorRebootVM(priv->monitor) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("failed to reboot domain"));
            goto endjob;
        }
    }

    if (state == VIR_DOMAIN_RUNNING)
        virDomainObjSetState(vm, VIR_DOMAIN_RUNNING, VIR_DOMAIN_RUNNING_BOOTED);
    else
        virDomainObjSetState(vm, VIR_DOMAIN_RUNNING, VIR_DOMAIN_RUNNING_UNPAUSED);
    if (virDomainObjSave(vm, priv->driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainSuspend(virDomainPtr dom)
{
    virCHDomainObjPrivate *priv;
    virDomainObj *vm;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    priv = vm->privateData;
    cfg = virCHDriverGetConfig(priv->driver);

    if (virDomainSuspendEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (virDomainObjGetState(vm, NULL) != VIR_DOMAIN_RUNNING) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                       _("only can suspend running domain"));
        goto endjob;
    } else {
        if (virCHMonitorSuspendVM(priv->monitor) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                        _("failed to suspend domain"));
            goto endjob;
        }
    }

    virDomainObjSetState(vm, VIR_DOMAIN_PAUSED, VIR_DOMAIN_PAUSED_USER);
    if (virDomainObjSave(vm, priv->driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainResume(virDomainPtr dom)
{
    virCHDomainObjPrivate *priv;
    virDomainObj *vm;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    priv = vm->privateData;
    cfg = virCHDriverGetConfig(priv->driver);

    if (virDomainResumeEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (virDomainObjGetState(vm, NULL) != VIR_DOMAIN_PAUSED) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                       _("only can resume paused domain"));
        goto endjob;
    } else {
        if (virCHMonitorResumeVM(priv->monitor) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                        _("failed to resume domain"));
            goto endjob;
        }
    }

    virDomainObjSetState(vm, VIR_DOMAIN_RUNNING, VIR_DOMAIN_RUNNING_UNPAUSED);
    if (virDomainObjSave(vm, priv->driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

/**
 * chDomainDestroyFlags:
 * @dom: pointer to domain to destroy
 * @flags: extra flags; not used yet.
 *
 * Sends SIGKILL to Cloud-Hypervisor process to terminate it
 *
 * Returns 0 on success or -1 in case of error
 */
static int
chDomainDestroyFlags(virDomainPtr dom, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virDomainState state;
    virObjectEvent *event = NULL;
    virCHDomainObjPrivate *priv = NULL;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("destroying domain: name=%s,title=%s", vm->def->name, vm->def->title);

    priv = vm->privateData;

    if (virDomainDestroyFlagsEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    // FIXME: we use VIR_JOB_MODIFY instead of VIR_JOB_DESTROY here because
    // otherwise, an active migration can be interrupted by `virsh destroy`
    // which causes major issues with our state machine.
    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    // FIXME: we currently have to shutdown the VMM here
    // because CHV does not release the network file descriptors
    state = virDomainObjGetState(vm, NULL);
    if (state == VIR_DOMAIN_RUNNING || state == VIR_DOMAIN_PAUSED) {
        priv->shutdownInitiatedByHost = true;
        if (virCHMonitorShutdownVMM(priv->monitor) < 0) {
            priv->shutdownInitiatedByHost = false;
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                    _("failed to shutdown VMM"));
        }
    }

    if (virCHProcessStop(driver, vm, VIR_DOMAIN_SHUTOFF_DESTROYED) < 0)
        goto endjob;

    event = virDomainEventLifecycleNewFromObj(vm,
                                              VIR_DOMAIN_EVENT_STOPPED,
                                              VIR_DOMAIN_EVENT_STOPPED_DESTROYED);
    virCHDomainRemoveInactive(driver, vm);
    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    virObjectEventStateQueue(driver->domainEventState, event);

    return ret;
}

static int
chDomainDestroy(virDomainPtr dom)
{
    return chDomainDestroyFlags(dom, 0);
}

static int
chDomainSaveRestoreAdditionalValidation(virCHDriver *driver,
                                        virDomainDef *vmdef)
{
    /* SAVE and RESTORE are functional only without any host device
     * passthrough configuration */
    if  (vmdef->nhostdevs > 0) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("cannot save/restore domain with host devices"));
        return -1;
    }

    if (vmdef->nnets > 0) {
        if (!virBitmapIsBitSet(driver->chCaps, CH_RESTORE_WITH_NEW_TAPFDS)) {
            virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                           _("cannot save/restore domain with network devices"));
            return -1;
        }
    }

    return 0;
}

/**
 * chDoDomainSave:
 * @driver: pointer to driver structure
 * @vm: pointer to virtual machine structure. Must be locked before invocation.
 * @to_dir: directory path (CH needs directory input) to save the domain
 * @managed: whether the VM is managed or not
 *
 * Checks if the domain is running or paused, then suspends it and saves it
 * using CH's vmm.snapshot API. CH creates multiple files for config, memory,
 * device state into @to_dir.
 *
 * The libvirt XML file is written last: its existence marks the save as complete.
 *
 * Returns 0 on success or -1 in case of error
 */
static int
chDoDomainSave(virCHDriver *driver,
               virDomainObj *vm,
               const char *to_dir,
               bool managed)
{
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    virCHDomainObjPrivate *priv = vm->privateData;
    CHSaveXMLHeader hdr;
    virDomainState domainState;
    g_autofree char *to = NULL;
    g_autofree char *xml = NULL;
    uint32_t xml_len;
    VIR_AUTOCLOSE fd = -1;
    int ret = -1;

    if (chDomainSaveRestoreAdditionalValidation(driver, vm->def) < 0)
        goto end;

    if (chDomainHasBlockjob(vm)) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("domain has active block job"));
        goto end;
    }

    domainState = virDomainObjGetState(vm, NULL);
    if (domainState == VIR_DOMAIN_RUNNING) {
        if (virCHMonitorSuspendVM(priv->monitor) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("failed to suspend domain before saving"));
            goto end;
        }
        virDomainObjSetState(vm, VIR_DOMAIN_PAUSED, VIR_DOMAIN_PAUSED_SAVE);
    } else if (domainState != VIR_DOMAIN_PAUSED) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("only can save running/paused domain"));
        goto end;
    }

    if (virDirCreate(to_dir, 0770, cfg->user, cfg->group,
                     VIR_DIR_CREATE_ALLOW_EXIST) < 0) {
        virReportSystemError(errno, _("Failed to create SAVE dir %1$s"), to_dir);
        goto end;
    }

    /* The XML file's presence marks the save as complete: drop any
     * leftover from an earlier save and only recreate it after the
     * snapshot succeeded. */
    to = g_strdup_printf("%s/%s", to_dir, CH_SAVE_XML);
    if (unlink(to) < 0 && errno != ENOENT) {
        virReportSystemError(errno,
                             _("Failed to remove stale domain save xml file '%1$s'"),
                             to);
        goto end;
    }

    if (virCHMonitorSaveVM(priv->monitor, to_dir) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s", _("Failed to save domain"));
        goto end;
    }

    if ((fd = virFileOpenAs(to, O_CREAT|O_TRUNC|O_WRONLY, S_IRUSR|S_IWUSR,
                            cfg->user, cfg->group, 0)) < 0) {
        virReportSystemError(-fd,
                             _("Failed to create/open domain save xml file '%1$s'"),
                             to);
        goto end;
    }

    if ((xml = virDomainDefFormat(vm->def, driver->xmlopt, 0)) == NULL)
        goto end;
    xml_len = strlen(xml) + 1;

    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, CH_SAVE_MAGIC, sizeof(hdr.magic));
    hdr.xmlLen = xml_len;

    if (safewrite(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
        virReportSystemError(errno, "%s", _("Failed to write file header"));
        goto end;
    }

    if (safewrite(fd, xml, xml_len) != xml_len) {
        virReportSystemError(errno, "%s", _("Failed to write xml definition"));
        goto end;
    }

    if (virCHProcessStop(driver, vm, VIR_DOMAIN_SHUTOFF_SAVED) < 0 ) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                _("failed to stop CH process"));
    }

    vm->hasManagedSave = managed;
    ret = 0;

 end:
    if (ret < 0 && to) {
        /* Remove the marker on error, as the marker indicates a successful snapshot. */
        ignore_value(unlink(to));
    }
    return ret;
}

static int
chDomainSaveFlags(virDomainPtr dom, const char *to, const char *dxml, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm = NULL;
    int ret = -1;

    virCheckFlags(0, -1);
    if (dxml) {
        virReportError(VIR_ERR_ARGUMENT_UNSUPPORTED, "%s",
                       _("xml modification unsupported"));
        return -1;
    }

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("saving domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainSaveFlagsEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (chDoDomainSave(driver, vm, to, false) < 0)
        goto endjob;

    /* Remove if VM is not persistent */
    virCHDomainRemoveInactive(driver, vm);
    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainSave(virDomainPtr dom, const char *to)
{
    return chDomainSaveFlags(dom, to, NULL, 0);
}

static char *
chDomainSaveXMLRead(int fd)
{
    g_autofree char *xml = NULL;
    CHSaveXMLHeader hdr;

    if (saferead(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("failed to read CHSaveXMLHeader header"));
        return NULL;
    }

    if (memcmp(hdr.magic, CH_SAVE_MAGIC, sizeof(hdr.magic))) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("save image magic is incorrect"));
        return NULL;
    }

    if (hdr.xmlLen <= 0) {
        virReportError(VIR_ERR_OPERATION_FAILED,
                       _("invalid XML length: %1$d"), hdr.xmlLen);
        return NULL;
    }

    xml = g_new0(char, hdr.xmlLen);

    if (saferead(fd, xml, hdr.xmlLen) != hdr.xmlLen) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("failed to read XML"));
        return NULL;
    }

    return g_steal_pointer(&xml);
}

static int chDomainSaveImageRead(virConnectPtr conn,
                                 const char *path,
                                 virDomainDef **ret_def,
                                 unsigned int flags,
                                 int (*ensureACL)(virConnectPtr, virDomainDef *),
                                 int (*ensureACLWithFlags)(virConnectPtr,
                                                           virDomainDef *,
                                                           unsigned int))
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    g_autoptr(virDomainDef) def = NULL;
    g_autofree char *from = NULL;
    g_autofree char *xml = NULL;
    VIR_AUTOCLOSE fd = -1;
    int ret = -1;
    unsigned int parse_flags = VIR_DOMAIN_DEF_PARSE_INACTIVE |
                               VIR_DOMAIN_DEF_PARSE_SKIP_VALIDATE;

    from = g_strdup_printf("%s/%s", path, CH_SAVE_XML);
    if ((fd = virFileOpenAs(from, O_RDONLY, 0, cfg->user, cfg->group, 0)) < 0) {
        virReportSystemError(errno,
                             _("Failed to open domain save file '%1$s'"),
                             from);
        goto end;
    }

    if (!(xml = chDomainSaveXMLRead(fd)))
        goto end;

    if (ensureACL || ensureACLWithFlags) {
        /* Parse only the IDs for ACL checks */
        g_autoptr(virDomainDef) aclDef = virDomainDefIDsParseString(xml,
                                                                    driver->xmlopt,
                                                                    parse_flags);

        if (!aclDef)
            goto end;

        if (ensureACL && ensureACL(conn, aclDef) < 0)
            goto end;

        if (ensureACLWithFlags && ensureACLWithFlags(conn, aclDef, flags) < 0)
            goto end;
    }

    if (!(def = virDomainDefParseString(xml, driver->xmlopt, NULL, parse_flags)))
        goto end;

    *ret_def = g_steal_pointer(&def);
    ret = 0;

 end:
    return ret;
}

static char *
chDomainSaveImageGetXMLDesc(virConnectPtr conn,
                            const char *path,
                            unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virDomainDef) def = NULL;
    char *ret = NULL;

    virCheckFlags(VIR_DOMAIN_SAVE_IMAGE_XML_SECURE, NULL);

    if (chDomainSaveImageRead(conn, path, &def, flags,
                              virDomainSaveImageGetXMLDescEnsureACL,
                              NULL) < 0)
        goto cleanup;

    ret = virDomainDefFormat(def, driver->xmlopt,
                             virDomainDefFormatConvertXMLFlags(flags));

 cleanup:
    return ret;
}

static int
chDomainManagedSave(virDomainPtr dom, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm = NULL;
    g_autofree char *to = NULL;
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    DBG("managedsave domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainManagedSaveEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (!vm->persistent) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("cannot do managed save for transient domain"));
        goto endjob;
    }

    to = chDomainManagedSavePath(driver, vm);
    if (chDoDomainSave(driver, vm, to, true) < 0)
        goto endjob;

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainManagedSaveRemove(virDomainPtr dom, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    int ret = -1;
    g_autofree char *path = NULL;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainManagedSaveRemoveEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    path = chDomainManagedSavePath(driver, vm);

    if (virFileDeleteTree(path) < 0) {
        virReportSystemError(errno,
                             _("Failed to remove managed save path '%1$s'"),
                             path);
        goto cleanup;
    }

    vm->hasManagedSave = false;
    ret = 0;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static char *
chDomainManagedSaveGetXMLDesc(virDomainPtr dom, unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm = NULL;
    g_autoptr(virDomainDef) def = NULL;
    char *ret = NULL;
    g_autofree char *path = NULL;

    virCheckFlags(VIR_DOMAIN_SAVE_IMAGE_XML_SECURE, NULL);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    path = chDomainManagedSavePath(driver, vm);
    if (chDomainSaveImageRead(dom->conn, path, &def, flags,
                              NULL,
                              virDomainManagedSaveGetXMLDescEnsureACL) < 0)
        goto cleanup;

    ret = virDomainDefFormat(def, driver->xmlopt,
                             virDomainDefFormatConvertXMLFlags(flags));

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainHasManagedSaveImage(virDomainPtr dom, unsigned int flags)
{
    virDomainObj *vm = NULL;
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainHasManagedSaveImageEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    ret = vm->hasManagedSave;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainRestoreFlags(virConnectPtr conn,
                     const char *from,
                     const char *dxml,
                     unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    virDomainObj *vm = NULL;
    virCHDomainObjPrivate *priv;
    g_autoptr(virDomainDef) def = NULL;
    int ret = -1;
    g_autoptr(virCHDriverConfig) cfg = NULL;

    cfg = virCHDriverGetConfig(driver);

    virCheckFlags(0, -1);

    if (dxml) {
        virReportError(VIR_ERR_ARGUMENT_UNSUPPORTED, "%s",
                       _("xml modification unsupported"));
        return -1;
    }

    if (chDomainSaveImageRead(conn, from, &def, flags,
                              virDomainRestoreFlagsEnsureACL,
                              NULL) < 0)
        goto cleanup;

    if (chDomainSaveRestoreAdditionalValidation(driver, def) < 0)
        goto cleanup;

    if (!(vm = virDomainObjListAdd(driver->domains, &def,
                                   driver->xmlopt,
                                   VIR_DOMAIN_OBJ_LIST_ADD_LIVE |
                                   VIR_DOMAIN_OBJ_LIST_ADD_CHECK_LIVE,
                                   NULL)))
        goto cleanup;

    DBG("restoring domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virCHProcessStartRestore(driver, vm, from) < 0)
        goto endjob;

    priv = vm->privateData;
    if (virCHMonitorResumeVM(priv->monitor) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("failed to resume domain after restore"));
        goto endjob;
    }
    virDomainObjSetState(vm, VIR_DOMAIN_RUNNING, VIR_DOMAIN_RUNNING_RESTORED);

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    if (vm && ret < 0)
        virCHDomainRemoveInactive(driver, vm);
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainRestore(virConnectPtr conn, const char *from)
{
    return chDomainRestoreFlags(conn, from, NULL, 0);
}

static virDomainPtr chDomainLookupByID(virConnectPtr conn,
                                       int id)
{
    virCHDriver *driver = conn->privateData;
    virDomainObj *vm;
    virDomainPtr dom = NULL;

    vm = virDomainObjListFindByID(driver->domains, id);

    if (!vm) {
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching id '%1$d'"), id);
        goto cleanup;
    }

    if (virDomainLookupByIDEnsureACL(conn, vm->def) < 0)
        goto cleanup;

    dom = virGetDomain(conn, vm->def->name, vm->def->uuid, vm->def->id);

 cleanup:
    virDomainObjEndAPI(&vm);
    return dom;
}

static virDomainPtr chDomainLookupByName(virConnectPtr conn,
                                         const char *name)
{
    virCHDriver *driver = conn->privateData;
    virDomainObj *vm;
    virDomainPtr dom = NULL;

    vm = virDomainObjListFindByName(driver->domains, name);

    if (!vm) {
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching name '%1$s'"), name);
        goto cleanup;
    }

    if (virDomainLookupByNameEnsureACL(conn, vm->def) < 0)
        goto cleanup;

    dom = virGetDomain(conn, vm->def->name, vm->def->uuid, vm->def->id);

 cleanup:
    virDomainObjEndAPI(&vm);
    return dom;
}

static virDomainPtr chDomainLookupByUUID(virConnectPtr conn,
                                         const unsigned char *uuid)
{
    virCHDriver *driver = conn->privateData;
    virDomainObj *vm;
    virDomainPtr dom = NULL;

    vm = virDomainObjListFindByUUID(driver->domains, uuid);

    if (!vm) {
        char uuidstr[VIR_UUID_STRING_BUFLEN];
        virUUIDFormat(uuid, uuidstr);
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching uuid '%1$s'"), uuidstr);
        goto cleanup;
    }

    if (virDomainLookupByUUIDEnsureACL(conn, vm->def) < 0)
        goto cleanup;

    dom = virGetDomain(conn, vm->def->name, vm->def->uuid, vm->def->id);

 cleanup:
    virDomainObjEndAPI(&vm);
    return dom;
}

static int
chDomainGetState(virDomainPtr dom,
                 int *state,
                 int *reason,
                 unsigned int flags)
{
    virDomainObj *vm;
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetStateEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    *state = virDomainObjGetState(vm, reason);
    ret = 0;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static char *chDomainGetXMLDesc(virDomainPtr dom,
                                unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virDomainDef *def;
    char *ret = NULL;

    virCheckFlags(VIR_DOMAIN_XML_COMMON_FLAGS, NULL);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetXMLDescEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if ((flags & VIR_DOMAIN_XML_INACTIVE) && vm->newDef) {
        def = vm->newDef;
    } else {
        def = vm->def;
    }

    ret = virDomainDefFormat(def, driver->xmlopt,
                             virDomainDefFormatConvertXMLFlags(flags));

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int chDomainGetInfo(virDomainPtr dom,
                           virDomainInfoPtr info)
{
    virDomainObj *vm;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetInfoEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    info->state = virDomainObjGetState(vm, NULL);

    info->cpuTime = 0;

    info->maxMem = virDomainDefGetMemoryTotal(vm->def);
    info->memory = vm->def->mem.cur_balloon;
    info->nrVirtCpu = virDomainDefGetVcpus(vm->def);

    ret = 0;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}


static int
chDomainMemoryStats(virDomainPtr dom,
                    virDomainMemoryStatPtr stats,
                    unsigned int nr_stats,
                    unsigned int flags)
{
    virDomainObj *vm = NULL;
    g_autoptr(virJSONValue) info = NULL;
    unsigned long long actual;
    unsigned long long rss;
    size_t nstats = 0;
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom))) {
        goto cleanup;
    }

    if (virDomainMemoryStatsEnsureACL(dom->conn, vm->def) < 0) {
        goto cleanup;
    }

    if (virDomainObjBeginJob(vm, VIR_JOB_QUERY) < 0) {
        goto cleanup;
    }

    if (virDomainObjCheckActive(vm) < 0) {
        goto endjob;
    }

    /*
     * Do not retrieve statistics that require queries from CH when currently
     * receiving a migration. There are no meaningful values during an incoming
     * migration anyway and we avoid potential problems of CH handling API
     * requests during incoming migrations.
     * A caller should query the statistics during migration on the sender
     * side.
     */
    if (vm->job->asyncJob != VIR_ASYNC_JOB_MIGRATION_IN) {
        if (virCHMonitorGetInfo(virCHDomainGetMonitor(vm), &info) < 0) {
            goto endjob;
        }

        if (virJSONValueObjectGetNumberUlong(info, "memory_actual_size", &actual) < 0) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                        _("missing or invalid 'memory_actual_size' in info query result from cloud-hypervisor"));
            goto endjob;
        }

        if (nstats < nr_stats) {
            stats[nstats].tag = VIR_DOMAIN_MEMORY_STAT_ACTUAL_BALLOON;
            stats[nstats].val = actual / 1024;
            nstats++;
        }
    }

    if (virProcessGetStatInfo(NULL, NULL, NULL, NULL, &rss, vm->pid, 0) < 0) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("cannot get RSS for domain"));
    } else if (nstats < nr_stats) {
        stats[nstats].tag = VIR_DOMAIN_MEMORY_STAT_RSS;
        stats[nstats].val = rss;
        nstats++;
    }

    ret = nstats;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}


static void
chDomainGetStatsCpu(virDomainObj *vm,
                    virTypedParamList *params)
{
    unsigned long long cpuTime = 0;
    unsigned long long userTime = 0;
    unsigned long long sysTime = 0;

    if (!virDomainObjIsActive(vm)) {
        return;
    }

    if (virProcessGetStatInfo(&cpuTime, &userTime, &sysTime,
                              NULL, NULL, vm->pid, 0) < 0) {
        /* Statistics are best-effort. */
        virResetLastError();
        return;
    }

    virTypedParamListAddULLong(params, cpuTime, VIR_DOMAIN_STATS_CPU_TIME);
    virTypedParamListAddULLong(params, userTime, VIR_DOMAIN_STATS_CPU_USER);
    virTypedParamListAddULLong(params, sysTime, VIR_DOMAIN_STATS_CPU_SYSTEM);
}


static void
chDomainGetStatsVcpu(virDomainObj *vm,
                     virTypedParamList *params)
{
    unsigned int maxvcpus = virDomainDefGetVcpusMax(vm->def);
    unsigned int i;

    virTypedParamListAddUInt(params, virDomainDefGetVcpus(vm->def),
                             VIR_DOMAIN_STATS_VCPU_CURRENT);
    virTypedParamListAddUInt(params, maxvcpus,
                             VIR_DOMAIN_STATS_VCPU_MAXIMUM);

    if (!virDomainObjIsActive(vm) || !virCHDomainHasVcpuPids(vm)) {
        return;
    }

    for (i = 0; i < maxvcpus; i++) {
        virDomainVcpuDef *vcpu = virDomainDefGetVcpu(vm->def, i);
        pid_t vcpupid;
        unsigned long long cpuwait;

        if (!vcpu->online) {
            continue;
        }

        vcpupid = virCHDomainGetVcpuPid(vm, i);
        if (vcpupid <= 0) {
            continue;
        }

        if (virProcessGetSchedInfo(&cpuwait, vm->pid, vcpupid) < 0) {
            /* Statistics are best-effort. */
            virResetLastError();
            continue;
        }

        virTypedParamListAddULLong(params, cpuwait,
                                   VIR_DOMAIN_STATS_VCPU_PREFIX "%u" VIR_DOMAIN_STATS_VCPU_SUFFIX_WAIT,
                                   i);
    }
}


/*
 * Report host storage sizes for the disk's top-level local source. For
 * regular files, allocation comes from st_blocks and physical size from
 * st_size, so these values describe the host file rather than the guest's
 * filesystem usage.
 *
 * Collection is best-effort: unsupported or inaccessible sources omit size
 * fields and the capacity is only reported for raw disk types.
 */
static void
chDomainGetStatsOneBlock(virCHDriverConfig *cfg,
                         virDomainDiskDef *disk,
                         virTypedParamList *params,
                         size_t block_idx)
{
    virStorageSource *src = disk->src;
    VIR_AUTOCLOSE fd = -1;
    struct stat sb;
    g_autofree char *header = NULL;
    ssize_t headerLen = 0;

    if (!src || virStorageSourceIsEmpty(src) ||
        !virStorageSourceIsLocalStorage(src) ||
        !src->path) {
        return;
    }

    if ((fd = virFileOpenAs(src->path, O_RDONLY, 0,
                            cfg->user, cfg->group, 0)) < 0) {
        return;
    }

    if (fstat(fd, &sb) < 0) {
        return;
    }

    if (src->format != VIR_STORAGE_FILE_RAW &&
        (headerLen = virFileReadHeaderFD(fd, VIR_STORAGE_MAX_HEADER,
                                         &header)) < 0) {
        return;
    }

    if (virStorageSourceUpdateBackingSizes(src, fd, &sb) < 0) {
        virResetLastError();
        return;
    }

    virTypedParamListAddULLong(params, src->allocation,
                               VIR_DOMAIN_STATS_BLOCK_PREFIX "%zu" VIR_DOMAIN_STATS_BLOCK_SUFFIX_ALLOCATION,
                               block_idx);
    virTypedParamListAddULLong(params, src->physical,
                               VIR_DOMAIN_STATS_BLOCK_PREFIX "%zu" VIR_DOMAIN_STATS_BLOCK_SUFFIX_PHYSICAL,
                               block_idx);

    if (src->format != VIR_STORAGE_FILE_RAW &&
        virStorageSourceUpdateCapacity(src, header, headerLen) < 0) {
        virResetLastError();
        return;
    }

    virTypedParamListAddULLong(params, src->capacity,
                               VIR_DOMAIN_STATS_BLOCK_PREFIX "%zu" VIR_DOMAIN_STATS_BLOCK_SUFFIX_CAPACITY,
                               block_idx);
}


static void
chDomainGetStatsBlock(virCHDriverConfig *cfg,
                      virDomainObj *vm,
                      virTypedParamList *params)
{
    size_t i;

    virTypedParamListAddUInt(params, vm->def->ndisks,
                             VIR_DOMAIN_STATS_BLOCK_COUNT);

    for (i = 0; i < vm->def->ndisks; i++) {
        virDomainDiskDef *disk = vm->def->disks[i];

        virTypedParamListAddString(params, disk->dst,
                                   VIR_DOMAIN_STATS_BLOCK_PREFIX "%zu" VIR_DOMAIN_STATS_BLOCK_SUFFIX_NAME,
                                   i);
        chDomainGetStatsOneBlock(cfg, disk, params, i);
    }
}


static void
chDomainGetStatsInterface(virDomainObj *vm,
                          virTypedParamList *params)
{
    size_t i;

    if (!virDomainObjIsActive(vm)) {
        return;
    }

    virTypedParamListAddUInt(params, vm->def->nnets,
                             VIR_DOMAIN_STATS_NET_COUNT);

    for (i = 0; i < vm->def->nnets; i++) {
        virDomainNetDef *net = vm->def->nets[i];
        struct _virDomainInterfaceStats stats = { 0 };

        if (!net->ifname) {
            continue;
        }

        virTypedParamListAddString(params, net->ifname,
                                   VIR_DOMAIN_STATS_NET_PREFIX "%zu" VIR_DOMAIN_STATS_NET_SUFFIX_NAME,
                                   i);

        if (virNetDevTapInterfaceStats(net->ifname, &stats,
                                       !virDomainNetTypeSharesHostView(net)) < 0) {
            /* Statistics are best-effort. */
            virResetLastError();
            continue;
        }

#define CH_ADD_NET_PARAM(name, value) \
        if (value >= 0) { \
            virTypedParamListAddULLong(params, value, \
                                       VIR_DOMAIN_STATS_NET_PREFIX "%zu" VIR_DOMAIN_STATS_NET_SUFFIX_ ## name, \
                                       i); \
        }

        CH_ADD_NET_PARAM(RX_BYTES, stats.rx_bytes);
        CH_ADD_NET_PARAM(RX_PKTS, stats.rx_packets);
        CH_ADD_NET_PARAM(RX_ERRS, stats.rx_errs);
        CH_ADD_NET_PARAM(RX_DROP, stats.rx_drop);
        CH_ADD_NET_PARAM(TX_BYTES, stats.tx_bytes);
        CH_ADD_NET_PARAM(TX_PKTS, stats.tx_packets);
        CH_ADD_NET_PARAM(TX_ERRS, stats.tx_errs);
        CH_ADD_NET_PARAM(TX_DROP, stats.tx_drop);

#undef CH_ADD_NET_PARAM
    }
}


static int
chDomainGetStats(virConnectPtr conn,
                 virDomainObj *vm,
                 unsigned int stats,
                 virDomainStatsRecordPtr *record)
{
    virCHDriver *driver = conn->privateData;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    g_autoptr(virTypedParamList) params = virTypedParamListNew();
    g_autofree virDomainStatsRecordPtr tmp = NULL;

    if (stats & VIR_DOMAIN_STATS_CPU_TOTAL) {
        chDomainGetStatsCpu(vm, params);
    }

    if (stats & VIR_DOMAIN_STATS_VCPU) {
        chDomainGetStatsVcpu(vm, params);
    }

    if (stats & VIR_DOMAIN_STATS_BLOCK) {
        chDomainGetStatsBlock(cfg, vm, params);
    }

    if (stats & VIR_DOMAIN_STATS_INTERFACE) {
        chDomainGetStatsInterface(vm, params);
    }

    tmp = g_new0(virDomainStatsRecord, 1);

    if (!(tmp->dom = virGetDomain(conn, vm->def->name,
                                  vm->def->uuid, vm->def->id))) {
        return -1;
    }

    if (virTypedParamListSteal(params, &tmp->params, &tmp->nparams) < 0) {
        return -1;
    }

    *record = g_steal_pointer(&tmp);
    return 0;
}


static int
chConnectGetAllDomainStats(virConnectPtr conn,
                           virDomainPtr *doms,
                           unsigned int ndoms,
                           unsigned int stats,
                           virDomainStatsRecordPtr **retStats,
                           unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    const unsigned int supported = VIR_DOMAIN_STATS_CPU_TOTAL |
                                   VIR_DOMAIN_STATS_VCPU |
                                   VIR_DOMAIN_STATS_BLOCK |
                                   VIR_DOMAIN_STATS_INTERFACE;
    virDomainObj **vms = NULL;
    virDomainStatsRecordPtr *tmpstats = NULL;
    size_t nvms;
    size_t i;
    int nstats = 0;
    int ret = -1;
    unsigned int lflags = flags & (VIR_CONNECT_LIST_DOMAINS_FILTERS_ACTIVE |
                                   VIR_CONNECT_LIST_DOMAINS_FILTERS_PERSISTENT |
                                   VIR_CONNECT_LIST_DOMAINS_FILTERS_STATE);

    virCheckFlags(VIR_CONNECT_LIST_DOMAINS_FILTERS_ACTIVE |
                  VIR_CONNECT_LIST_DOMAINS_FILTERS_PERSISTENT |
                  VIR_CONNECT_LIST_DOMAINS_FILTERS_STATE |
                  VIR_CONNECT_GET_ALL_DOMAINS_STATS_ENFORCE_STATS, -1);

    if (virConnectGetAllDomainStatsEnsureACL(conn) < 0) {
        return -1;
    }

    if (stats == 0) {
        stats = supported;
    } else if ((flags & VIR_CONNECT_GET_ALL_DOMAINS_STATS_ENFORCE_STATS) &&
               (stats & ~supported)) {
        virReportError(VIR_ERR_ARGUMENT_UNSUPPORTED,
                       _("Stats types bits 0x%1$x are not supported by this daemon"),
                       stats & ~supported);
        return -1;
    } else {
        stats &= supported;
    }

    if (ndoms) {
        if (virDomainObjListConvert(driver->domains, conn, doms, ndoms, &vms,
                                    &nvms, virConnectGetAllDomainStatsCheckACL,
                                    lflags, true) < 0) {
            return -1;
        }
    } else {
        virDomainObjListCollect(driver->domains, conn, &vms, &nvms,
                                virConnectGetAllDomainStatsCheckACL,
                                lflags);
    }

    tmpstats = g_new0(virDomainStatsRecordPtr, nvms + 1);

    for (i = 0; i < nvms; i++) {
        virDomainStatsRecordPtr tmp = NULL;

        VIR_WITH_OBJECT_LOCK_GUARD(vms[i]) {
            if (chDomainGetStats(conn, vms[i], stats, &tmp) < 0) {
                goto cleanup;
            }
        }

        if (!tmp) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("cannot create domain statistics record"));
            goto cleanup;
        }

        tmpstats[nstats++] = tmp;
    }

    *retStats = g_steal_pointer(&tmpstats);
    ret = nstats;

 cleanup:
    virDomainStatsRecordListFree(tmpstats);
    virObjectListFreeCount(vms, nvms);
    return ret;
}

static int
chDomainOpenConsole(virDomainPtr dom,
                    const char *dev_name,
                    virStreamPtr st,
                    unsigned int flags)
{
     virDomainObj *vm = NULL;
     int ret = -1;
     size_t i;
     virDomainChrDef *chr = NULL;
     virCHDomainObjPrivate *priv;

     virCheckFlags(VIR_DOMAIN_CONSOLE_SAFE | VIR_DOMAIN_CONSOLE_FORCE, -1);

     if (!(vm = virCHDomainObjFromDomain(dom)))
          goto cleanup;

     if (virDomainOpenConsoleEnsureACL(dom->conn, vm->def) < 0)
          goto cleanup;

     if (virDomainObjCheckActive(vm) < 0)
          goto cleanup;

     priv = vm->privateData;

     if (dev_name) {
          for (i = 0; !chr && i < vm->def->nconsoles; i++) {
               if (vm->def->consoles[i]->info.alias &&
                   STREQ(dev_name, vm->def->consoles[i]->info.alias))
                    chr = vm->def->consoles[i];
          }
          for (i = 0; !chr && i < vm->def->nserials; i++) {
               if (STREQ(dev_name, vm->def->serials[i]->info.alias))
                    chr = vm->def->serials[i];
          }
     } else {
          if (vm->def->nconsoles &&
              vm->def->consoles[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY)
               chr = vm->def->consoles[0];
          else if (vm->def->nserials &&
                   vm->def->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_PTY)
               chr = vm->def->serials[0];
     }

     if (!chr) {
          virReportError(VIR_ERR_INTERNAL_ERROR, _("cannot find character device %1$s"),
                         NULLSTR(dev_name));
          goto cleanup;
     }

     if (chr->source->type != VIR_DOMAIN_CHR_TYPE_PTY) {
          virReportError(VIR_ERR_INTERNAL_ERROR,
                         _("character device %1$s is not using a PTY"),
                         dev_name ? dev_name : NULLSTR(chr->info.alias));
          goto cleanup;
     }

     /* handle mutually exclusive access to console devices */
     ret = virChrdevOpen(priv->chrdevs, chr->source, st,
                         (flags & VIR_DOMAIN_CONSOLE_FORCE) != 0);

     if (ret == 1) {
          virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                         _("Active console session exists for this domain"));
          ret = -1;
     }

 cleanup:
     virDomainObjEndAPI(&vm);
     return ret;
}

static int chStateCleanup(void)
{
    if (ch_driver == NULL)
        return -1;

    if (ch_driver->domains) {
        virDomainObjListForEach(ch_driver->domains, false,
                                chDomainObjUnrefMonitor, NULL);
    }

    virThreadPoolFree(ch_driver->workerPool);
    virBitmapFree(ch_driver->chCaps);
    virSysinfoDefFree(ch_driver->hostsysinfo);
    virPortAllocatorRangeFree(ch_driver->migrationPorts);
    virInhibitorFree(ch_driver->inhibitor);
    virObjectUnref(ch_driver->config);
    virObjectUnref(ch_driver->xmlopt);
    virObjectUnref(ch_driver->caps);
    virObjectUnref(ch_driver->domains);
    virObjectUnref(ch_driver->hostdevMgr);
    virObjectUnref(ch_driver->domainEventState);
    virCondDestroy(&ch_driver->eventHandlerCond);
    virMutexDestroy(&ch_driver->lock);
    g_clear_pointer(&ch_driver, g_free);

    return 0;
}

/* Caller holds the domain lock and has reattached the monitor. */
static int
chDomainReconcileBlockCopiesAfterReconnect(virDomainObj *vm)
{
    size_t i;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        return -1;

    for (i = 0; i < vm->def->ndisks; i++) {
        virDomainDiskDef *disk = vm->def->disks[i];

        if (disk->mirror &&
            disk->mirrorJob == VIR_DOMAIN_BLOCK_JOB_TYPE_COPY &&
            chDomainBlockJobRefresh(vm, disk, NULL) < 0) {
            VIR_WARN("Unable to refresh block copy for disk '%s' of domain '%s'",
                     disk->dst, vm->def->name);
            virResetLastError();
        }
    }

    virDomainObjEndJob(vm);
    return 0;
}

static int
chDomainReattach(virDomainObj *vm, void*data) {
    virCHDriver *driver = data;
    virCHDomainObjPrivate *priv = vm->privateData;
    // virCHMonitor *mon = priv->monitor;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(ch_driver);
    VIR_LOCK_GUARD lock = virObjectLockGuard(vm);
    virDomainState state = virDomainObjGetState(vm, NULL);

    DBG("Reattach to domain: %s", vm->def->name);

    /* hasManagedSave only lives in memory; rediscover it, or managed
     * save images would be forgotten (and fresh-booted over) after a
     * daemon restart. */
    {
        g_autofree char *save_xml = g_strdup_printf("%s/%s.save/%s",
                                                    cfg->saveDir,
                                                    vm->def->name,
                                                    CH_SAVE_XML);
        vm->hasManagedSave = virFileExists(save_xml);
    }

    if (state == VIR_DOMAIN_RUNNING || state == VIR_DOMAIN_PAUSED) {
        /* Rederive the pidfile so that virCHProcessStopOrKill() gracefully
         * deletes it from the state directory. */
        if (!priv->pidfile)
            priv->pidfile = virPidFileBuildPath(cfg->stateDir, vm->def->name);

        priv->monitor = virCHMonitorReattach(vm, cfg, driver);
        if (priv->monitor &&
            chDomainReconcileBlockCopiesAfterReconnect(vm) < 0)
            return -1;
    }

    return 0;
}

static void
processMonitorEOFEvent(virCHDriver *driver,
                       virDomainObj *vm,
                       int domid)
{
    int eventReason = VIR_DOMAIN_EVENT_STOPPED_SHUTDOWN;
    int stopReason = VIR_DOMAIN_SHUTOFF_SHUTDOWN;
    virObjectEvent *event = NULL;

    DBG("Received Monitor EOF. The domain might crashed.");

    if (vm->def->id != domid) {
        VIR_DEBUG("Domain %s was restarted, ignoring EOF",
                  vm->def->name);
        return;
    }

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0) {
        return;
    }

    if (!virDomainObjIsActive(vm)) {
        VIR_DEBUG("Domain %p '%s' is not active, ignoring EOF",
                  vm, vm->def->name);
        goto endjob;
    }

    if (virDomainObjGetState(vm, NULL) != VIR_DOMAIN_SHUTDOWN) {
        VIR_DEBUG("Monitor connection to '%s' closed without SHUTDOWN event; "
                  "assuming the domain crashed", vm->def->name);
        eventReason = VIR_DOMAIN_EVENT_STOPPED_FAILED;
        stopReason = VIR_DOMAIN_SHUTOFF_CRASHED;
    }

    /* TODO: Handle pending migrations */

    event = virDomainEventLifecycleNewFromObj(vm, VIR_DOMAIN_EVENT_STOPPED,
                                              eventReason);
    virCHProcessStop(driver, vm, stopReason);
    virObjectEventStateQueue(driver->domainEventState, event);

 endjob:
    virDomainObjEndJob(vm);
}

static void chProcessEventHandler(void *data, void *opaque)
{
    struct chProcessEvent *processEvent = data;
    virDomainObj *vm = processEvent->vm;
    virCHDriver *driver = opaque;

    virObjectLock(vm);
    switch (processEvent->eventType) {
    case CH_PROCESS_EVENT_MONITOR_EOF:
        processMonitorEOFEvent(driver, vm, GPOINTER_TO_INT(processEvent->data));
        break;
    case CH_PROCESS_EVENT_LAST:
        break;
    }
    virDomainObjEndAPI(&vm);
    g_free(processEvent);
}

static virDrvStateInitResult
chStateInitialize(bool privileged,
                  const char *root,
                  bool monolithic G_GNUC_UNUSED,
                  virStateInhibitCallback callback G_GNUC_UNUSED,
                  void *opaque G_GNUC_UNUSED)
{
    int ret = VIR_DRV_STATE_INIT_ERROR;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    g_autoptr(virIdentity) identity = virIdentityGetCurrent();
    int rv;

    if (root != NULL) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("Driver does not support embedded mode"));
        return -1;
    }

    ch_driver = g_new0(virCHDriver, 1);

    if (virMutexInit(&ch_driver->lock) < 0) {
        g_free(ch_driver);
        return VIR_DRV_STATE_INIT_ERROR;
    }
    if (virCondInit(&ch_driver->eventHandlerCond) < 0) {
        virMutexDestroy(&ch_driver->lock);
        g_free(ch_driver);
        return VIR_DRV_STATE_INIT_ERROR;
    }

    if (!(ch_driver->domains = virDomainObjListNew()))
        goto cleanup;

    if (!(ch_driver->caps = virCHDriverCapsInit()))
        goto cleanup;

    if (!virCapabilitiesDomainSupported(ch_driver->caps, -1,
                                        VIR_ARCH_NONE, VIR_DOMAIN_VIRT_KVM, false) &&
        !virCapabilitiesDomainSupported(ch_driver->caps, -1,
                                        VIR_ARCH_NONE, VIR_DOMAIN_VIRT_HYPERV, false)) {
        VIR_INFO("/dev/kvm and /dev/mshv are missing. CH driver failed to initialize.");
        ret = VIR_DRV_STATE_INIT_SKIPPED;
        goto cleanup;
    }

    if (!(ch_driver->xmlopt = chDomainXMLConfInit(ch_driver)))
        goto cleanup;

    if (privileged)
        ch_driver->hostsysinfo = virSysinfoRead();

    if (!(ch_driver->config = virCHDriverConfigNew(privileged)))
        goto cleanup;

    if (!(ch_driver->hostdevMgr = virHostdevManagerGetDefault()))
        goto cleanup;

    if (!(ch_driver->domainEventState = virObjectEventStateNew()))
        goto cleanup;

    ch_driver->inhibitor = virInhibitorNew(
        VIR_INHIBITOR_WHAT_SHUTDOWN,
        _("Libvirt CHV"),
        _("CHV virtual machines are running"),
        VIR_INHIBITOR_MODE_DELAY,
        callback,
        opaque);

        /* Allocate bitmap for migration port reservation */
    if (!(ch_driver->migrationPorts =
          virPortAllocatorRangeNew(_("migration"),
                                   49152,
                                   49216)))
        goto cleanup;

    if ((rv = chExtractVersion(ch_driver)) < 0) {
        if (rv == -2)
            ret = VIR_DRV_STATE_INIT_SKIPPED;
        goto cleanup;
    }

    ch_driver->chCaps = virCHCapsInitCHVersionCaps(ch_driver->version);

    /* Get all the running persistent or transient configs first */
    cfg = virCHDriverGetConfig(ch_driver);
    DBG("Loading old configs. state dir %s config dir: %s", cfg->stateDir, cfg->configDir);
    if (virDomainObjListLoadAllConfigs(ch_driver->domains,
                                       cfg->stateDir,
                                       NULL, true,
                                       ch_driver->xmlopt,
                                       NULL, NULL) < 0)
        goto cleanup;

    /* Then inactive persistent configs */
    if (virDomainObjListLoadAllConfigs(ch_driver->domains,
                                       cfg->configDir,
                                       cfg->autostartDir, false,
                                       ch_driver->xmlopt,
                                       NULL, NULL) < 0)
        goto cleanup;

    ch_driver->privileged = privileged;

    ch_driver->workerPool = virThreadPoolNewFull(0, 1, 0, chProcessEventHandler,
                                                          "ch-event",
                                                          identity,
                                                          ch_driver);

    virDomainObjListForEach(ch_driver->domains,
                            true,
                            chDomainReattach,
                            ch_driver);

    ret = VIR_DRV_STATE_INIT_COMPLETE;

 cleanup:
    if (ret != VIR_DRV_STATE_INIT_COMPLETE)
        chStateCleanup();
    return ret;
}

/* Which features are supported by this driver? */
static int
chConnectSupportsFeature(virConnectPtr conn,
                         int feature)
{
    int supported;

    if (virConnectSupportsFeatureEnsureACL(conn) < 0)
        return -1;

    if (virDriverFeatureIsGlobal(feature, &supported))
        return supported;

    switch ((virDrvFeature) feature) {
        case VIR_DRV_FEATURE_REMOTE:
        case VIR_DRV_FEATURE_PROGRAM_KEEPALIVE:
        case VIR_DRV_FEATURE_REMOTE_CLOSE_CALLBACK:
        case VIR_DRV_FEATURE_REMOTE_EVENT_CALLBACK:
        case VIR_DRV_FEATURE_TYPED_PARAM_STRING:
        case VIR_DRV_FEATURE_NETWORK_UPDATE_HAS_CORRECT_ORDER:
        case VIR_DRV_FEATURE_FD_PASSING:
            virReportError(VIR_ERR_CONFIG_UNSUPPORTED,
                           _("Global feature %1$d should have already been handled"),
                           feature);
            return -1;
        case VIR_DRV_FEATURE_MIGRATION_V3:
        case VIR_DRV_FEATURE_MIGRATION_P2P:
        case VIR_DRV_FEATURE_MIGRATION_PARAMS:
            return 1;
        case VIR_DRV_FEATURE_MIGRATION_V2:
        case VIR_DRV_FEATURE_MIGRATE_CHANGE_PROTECTION:
        case VIR_DRV_FEATURE_XML_MIGRATABLE:
        case VIR_DRV_FEATURE_MIGRATION_OFFLINE:
        case VIR_DRV_FEATURE_MIGRATION_DIRECT:
        case VIR_DRV_FEATURE_MIGRATION_V1:
        default:
            return 0;
    }
}

static int
chDomainGetVcpusFlags(virDomainPtr dom,
                      unsigned int flags)
{
    virDomainObj *vm;
    virDomainDef *def;
    int ret = -1;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG |
                  VIR_DOMAIN_VCPU_MAXIMUM | VIR_DOMAIN_VCPU_GUEST, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainGetVcpusFlagsEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (!(def = virDomainObjGetOneDef(vm, flags)))
        goto cleanup;

    if (flags & VIR_DOMAIN_VCPU_MAXIMUM)
        ret = virDomainDefGetVcpusMax(def);
    else
        ret = virDomainDefGetVcpus(def);


 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainGetMaxVcpus(virDomainPtr dom)
{
    return chDomainGetVcpusFlags(dom,
                                 (VIR_DOMAIN_AFFECT_LIVE |
                                  VIR_DOMAIN_VCPU_MAXIMUM));
}

static int
chDomainGetVcpuPinInfo(virDomain *dom,
                       int ncpumaps,
                       unsigned char *cpumaps,
                       int maplen,
                       unsigned int flags)
{
    virDomainObj *vm = NULL;
    virDomainDef *def;
    bool live;
    int ret = -1;

    g_autoptr(virBitmap) hostcpus = NULL;
    virBitmap *autoCpuset = NULL;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE | VIR_DOMAIN_AFFECT_CONFIG, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetVcpuPinInfoEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (!(def = virDomainObjGetOneDefState(vm, flags, &live)))
        goto cleanup;

    if (!(hostcpus = virHostCPUGetAvailableCPUsBitmap()))
        goto cleanup;

    if (live)
        autoCpuset = CH_DOMAIN_PRIVATE(vm)->autoCpuset;

    ret = virDomainDefGetVcpuPinInfoHelper(def, maplen, ncpumaps, cpumaps,
                                           hostcpus, autoCpuset);
 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chNodeGetCPUMap(virConnectPtr conn,
                unsigned char **cpumap,
                unsigned int *online,
                unsigned int flags)
{
    virCheckFlags(0, -1);

    if (virNodeGetCPUMapEnsureACL(conn) < 0)
        return -1;

    return virHostCPUGetMap(cpumap, online);
}


static int
chDomainHelperGetVcpus(virDomainObj *vm,
                       virVcpuInfoPtr info,
                       unsigned long long *cpuwait,
                       int maxinfo,
                       unsigned char *cpumaps,
                       int maplen)
{
    size_t ncpuinfo = 0;
    size_t i;

    if (maxinfo == 0)
        return 0;

    if (!virCHDomainHasVcpuPids(vm)) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                       "%s", _("cpu affinity is not supported"));
        return -1;
    }

    if (info)
        memset(info, 0, sizeof(*info) * maxinfo);

    if (cpumaps)
        memset(cpumaps, 0, sizeof(*cpumaps) * maxinfo);

    for (i = 0; i < virDomainDefGetVcpusMax(vm->def) && ncpuinfo < maxinfo; i++) {
        virDomainVcpuDef *vcpu = virDomainDefGetVcpu(vm->def, i);
        pid_t vcpupid = virCHDomainGetVcpuPid(vm, i);
        virVcpuInfoPtr vcpuinfo = info + ncpuinfo;

        if (!vcpu->online)
            continue;

        if (info) {
            vcpuinfo->number = i;
            vcpuinfo->state = VIR_VCPU_RUNNING;
            if (virProcessGetStatInfo(&vcpuinfo->cpuTime,
                                      NULL, NULL,
                                      &vcpuinfo->cpu, NULL,
                                      vm->pid, vcpupid) < 0) {
                virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                               _("cannot get vCPU placement & pCPU time"));
                return -1;
            }
        }

        if (cpumaps) {
            unsigned char *cpumap = VIR_GET_CPUMAP(cpumaps, maplen, ncpuinfo);
            g_autoptr(virBitmap) map = NULL;

            if (!(map = virProcessGetAffinity(vcpupid)))
                return -1;

            virBitmapToDataBuf(map, cpumap, maplen);
        }

        if (cpuwait) {
            if (virProcessGetSchedInfo(&(cpuwait[ncpuinfo]), vm->pid, vcpupid) < 0)
                return -1;
        }

        ncpuinfo++;
    }

    return ncpuinfo;
}

static int
chDomainGetVcpus(virDomainPtr dom,
                 virVcpuInfoPtr info,
                 int maxinfo,
                 unsigned char *cpumaps,
                 int maplen)
{
    virDomainObj *vm;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetVcpusEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("cannot retrieve vcpu information for inactive domain"));
        goto cleanup;
    }

    ret = chDomainHelperGetVcpus(vm, info, NULL, maxinfo, cpumaps, maplen);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainPinVcpuLive(virDomainObj *vm,
                    virDomainDef *def,
                    int vcpu,
                    virCHDriver *driver,
                    virCHDriverConfig *cfg,
                    virBitmap *cpumap)
{
    g_autoptr(virBitmap) tmpmap = NULL;
    g_autoptr(virCgroup) cgroup_vcpu = NULL;
    virDomainVcpuDef *vcpuinfo;
    virCHDomainObjPrivate *priv = vm->privateData;

    if (!virCHDomainHasVcpuPids(vm)) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                       "%s", _("cpu affinity is not supported"));
        return -1;
    }

    if (!(vcpuinfo = virDomainDefGetVcpu(def, vcpu))) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("vcpu %1$d is out of range of live cpu count %2$d"),
                       vcpu, virDomainDefGetVcpusMax(def));
        return -1;
    }

    if (!(tmpmap = virBitmapNewCopy(cpumap)))
        return -1;

    if (vcpuinfo->online) {
        /* Configure the corresponding cpuset cgroup before set affinity. */
        if (virCgroupHasController(priv->cgroup, VIR_CGROUP_CONTROLLER_CPUSET)) {
            if (virCgroupNewThread(priv->cgroup, VIR_CGROUP_THREAD_VCPU, vcpu,
                                   false, &cgroup_vcpu) < 0)
                return -1;
            if (virDomainCgroupSetupCpusetCpus(cgroup_vcpu, cpumap) < 0)
                return -1;
        }

        if (virProcessSetAffinity(virCHDomainGetVcpuPid(vm, vcpu), cpumap, false) < 0)
            return -1;
    }

    virBitmapFree(vcpuinfo->cpumask);
    vcpuinfo->cpumask = g_steal_pointer(&tmpmap);

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0)
        return -1;

    return 0;
}

static int
chDomainPinVcpuFlags(virDomainPtr dom,
                     unsigned int vcpu,
                     unsigned char *cpumap,
                     int maplen,
                     unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virDomainDef *def;
    virDomainDef *persistentDef;
    int ret = -1;
    g_autoptr(virBitmap) pcpumap = NULL;
    virDomainVcpuDef *vcpuinfo = NULL;
    g_autoptr(virCHDriverConfig) cfg = NULL;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    cfg = virCHDriverGetConfig(driver);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainPinVcpuFlagsEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjGetDefs(vm, flags, &def, &persistentDef) < 0)
        goto endjob;

    if (persistentDef &&
        !(vcpuinfo = virDomainDefGetVcpu(persistentDef, vcpu))) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("vcpu %1$d is out of range of persistent cpu count %2$d"),
                       vcpu, virDomainDefGetVcpus(persistentDef));
        goto endjob;
    }

    if (!(pcpumap = virBitmapNewData(cpumap, maplen)))
        goto endjob;

    if (virBitmapIsAllClear(pcpumap)) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("Empty cpu list for pinning"));
        goto endjob;
    }

    if (def &&
        chDomainPinVcpuLive(vm, def, vcpu, driver, cfg, pcpumap) < 0)
        goto endjob;

    if (persistentDef) {
        virBitmapFree(vcpuinfo->cpumask);
        vcpuinfo->cpumask = g_steal_pointer(&pcpumap);
        ret = virDomainDefSave(persistentDef, driver->xmlopt, cfg->configDir);
        goto endjob;
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainPinVcpu(virDomainPtr dom,
                unsigned int vcpu,
                unsigned char *cpumap,
                int maplen)
{
    return chDomainPinVcpuFlags(dom, vcpu, cpumap, maplen,
                                VIR_DOMAIN_AFFECT_LIVE);
}



static int
chDomainGetEmulatorPinInfo(virDomainPtr dom,
                           unsigned char *cpumaps,
                           int maplen,
                           unsigned int flags)
{
    virDomainObj *vm = NULL;
    virDomainDef *def;
    virCHDomainObjPrivate *priv;
    bool live;
    int ret = -1;
    virBitmap *cpumask = NULL;
    g_autoptr(virBitmap) bitmap = NULL;
    virBitmap *autoCpuset = NULL;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainGetEmulatorPinInfoEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (!(def = virDomainObjGetOneDefState(vm, flags, &live)))
        goto cleanup;

    if (live) {
        priv = vm->privateData;
        autoCpuset = priv->autoCpuset;
    }
    if (def->cputune.emulatorpin) {
        cpumask = def->cputune.emulatorpin;
    } else if (def->cpumask) {
        cpumask = def->cpumask;
    } else if (vm->def->placement_mode == VIR_DOMAIN_CPU_PLACEMENT_MODE_AUTO &&
               autoCpuset) {
        cpumask = autoCpuset;
    } else {
        if (!(bitmap = virHostCPUGetAvailableCPUsBitmap()))
            goto cleanup;
        cpumask = bitmap;
    }

    virBitmapToDataBuf(cpumask, cpumaps, maplen);

    ret = 1;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainPinEmulator(virDomainPtr dom,
                    unsigned char *cpumap,
                    int maplen,
                    unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    virDomainDef *def;
    virDomainDef *persistentDef;
    int ret = -1;
    virCHDomainObjPrivate *priv;
    g_autoptr(virBitmap) pcpumap = NULL;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    virTypedParameterPtr eventParams = NULL;
    int eventNparams = 0;
    int eventMaxparams = 0;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    cfg = virCHDriverGetConfig(driver);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainPinEmulatorEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjGetDefs(vm, flags, &def, &persistentDef) < 0)
        goto endjob;

    priv = vm->privateData;

    if (!(pcpumap = virBitmapNewData(cpumap, maplen)))
        goto endjob;

    if (virBitmapIsAllClear(pcpumap)) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("Empty cpu list for pinning"));
        goto endjob;
    }

    if (def) {
        g_autoptr(virCgroup) cgroup_emulator = NULL;
        g_autofree char *str = NULL;

        if (virCgroupHasController(priv->cgroup, VIR_CGROUP_CONTROLLER_CPUSET)) {
            if (virCgroupNewThread(priv->cgroup, VIR_CGROUP_THREAD_EMULATOR,
                                   0, false, &cgroup_emulator) < 0)
                goto endjob;

            if (virDomainCgroupSetupCpusetCpus(cgroup_emulator, pcpumap) < 0) {
                virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                               _("failed to set cpuset.cpus in cgroup for emulator threads"));
                goto endjob;
            }
        }

        if (virProcessSetAffinity(vm->pid, pcpumap, false) < 0)
            goto endjob;

        g_clear_pointer(&def->cputune.emulatorpin, virBitmapFree);

        if (!(def->cputune.emulatorpin = virBitmapNewCopy(pcpumap)))
            goto endjob;

        if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0)
            goto endjob;

        str = virBitmapFormat(pcpumap);
        if (virTypedParamsAddString(&eventParams, &eventNparams,
                                    &eventMaxparams,
                                    VIR_DOMAIN_TUNABLE_CPU_EMULATORPIN,
                                    str) < 0)
            goto endjob;
    }

    if (persistentDef) {
        virBitmapFree(persistentDef->cputune.emulatorpin);
        persistentDef->cputune.emulatorpin = virBitmapNewCopy(pcpumap);

        ret = virDomainDefSave(persistentDef, driver->xmlopt, cfg->configDir);
        goto endjob;
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

#define CH_NB_NUMA_PARAM 2

static int
chDomainGetNumaParameters(virDomainPtr dom,
                          virTypedParameterPtr params,
                          int *nparams,
                          unsigned int flags)
{
    size_t i;
    virDomainObj *vm = NULL;
    virDomainNumatuneMemMode tmpmode = VIR_DOMAIN_NUMATUNE_MEM_STRICT;
    virCHDomainObjPrivate *priv;
    g_autofree char *nodeset = NULL;
    int ret = -1;
    virDomainDef *def = NULL;
    bool live = false;
    virBitmap *autoNodeset = NULL;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG |
                  VIR_TYPED_PARAM_STRING_OKAY, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;
    priv = vm->privateData;

    if (virDomainGetNumaParametersEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (!(def = virDomainObjGetOneDefState(vm, flags, &live)))
        goto cleanup;

    if (live)
        autoNodeset = priv->autoNodeset;

    if ((*nparams) == 0) {
        *nparams = CH_NB_NUMA_PARAM;
        ret = 0;
        goto cleanup;
    }

    for (i = 0; i < CH_NB_NUMA_PARAM && i < *nparams; i++) {
        virMemoryParameterPtr param = &params[i];

        switch (i) {
        case 0: /* fill numa mode here */
            ignore_value(virDomainNumatuneGetMode(def->numa, -1, &tmpmode));

            if (virTypedParameterAssign(param, VIR_DOMAIN_NUMA_MODE,
                                        VIR_TYPED_PARAM_INT, tmpmode) < 0)
                goto cleanup;

            break;

        case 1: /* fill numa nodeset here */
            nodeset = virDomainNumatuneFormatNodeset(def->numa, autoNodeset, -1);

            if (!nodeset ||
                virTypedParameterAssign(param, VIR_DOMAIN_NUMA_NODESET,
                                        VIR_TYPED_PARAM_STRING, nodeset) < 0)
                goto cleanup;

            nodeset = NULL;
            break;

        default:
            break;
            /* should not hit here */
        }
    }

    if (*nparams > CH_NB_NUMA_PARAM)
        *nparams = CH_NB_NUMA_PARAM;
    ret = 0;

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainSetNumaParamsLive(virDomainObj *vm,
                          virBitmap *nodeset)
{
    g_autoptr(virCgroup) cgroup_temp = NULL;
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autofree char *nodeset_str = NULL;
    virDomainNumatuneMemMode mode;
    size_t i = 0;

    if (virDomainNumatuneGetMode(vm->def->numa, -1, &mode) == 0 &&
        mode != VIR_DOMAIN_NUMATUNE_MEM_RESTRICTIVE) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("change of nodeset for running domain requires strict numa mode"));
        return -1;
    }

    if (!virNumaNodesetIsAvailable(nodeset))
        return -1;

    /* Ensure the cpuset string is formatted before passing to cgroup */
    nodeset_str = virBitmapFormat(nodeset);

    if (virCgroupNewThread(priv->cgroup, VIR_CGROUP_THREAD_EMULATOR, 0,
                           false, &cgroup_temp) < 0 ||
        virCgroupSetCpusetMems(cgroup_temp, nodeset_str) < 0)
        return -1;


    for (i = 0; i < virDomainDefGetVcpusMax(vm->def); i++) {
        virDomainVcpuDef *vcpu = virDomainDefGetVcpu(vm->def, i);

        if (!vcpu->online)
            continue;

        if (virCgroupNewThread(priv->cgroup, VIR_CGROUP_THREAD_VCPU, i,
                               false, &cgroup_temp) < 0 ||
            virCgroupSetCpusetMems(cgroup_temp, nodeset_str) < 0)
            return -1;
    }

    for (i = 0; i < vm->def->niothreadids; i++) {
        if (virCgroupNewThread(priv->cgroup, VIR_CGROUP_THREAD_IOTHREAD,
                               vm->def->iothreadids[i]->iothread_id,
                               false, &cgroup_temp) < 0 ||
            virCgroupSetCpusetMems(cgroup_temp, nodeset_str) < 0)
            return -1;
    }

    /* set nodeset for root cgroup */
    if (virCgroupSetCpusetMems(priv->cgroup, nodeset_str) < 0)
        return -1;

    return 0;
}

static int
chDomainSetNumaParameters(virDomainPtr dom,
                          virTypedParameterPtr params,
                          int nparams,
                          unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    size_t i;
    virDomainDef *def;
    virDomainDef *persistentDef;
    virDomainObj *vm = NULL;
    int ret = -1;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    virCHDomainObjPrivate *priv;
    g_autoptr(virBitmap) nodeset = NULL;
    virDomainNumatuneMemMode config_mode;
    int mode = -1;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    if (virTypedParamsValidate(params, nparams,
                               VIR_DOMAIN_NUMA_MODE,
                               VIR_TYPED_PARAM_INT,
                               VIR_DOMAIN_NUMA_NODESET,
                               VIR_TYPED_PARAM_STRING,
                               NULL) < 0)
        return -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainSetNumaParametersEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    priv = vm->privateData;
    cfg = virCHDriverGetConfig(driver);

    for (i = 0; i < nparams; i++) {
        virTypedParameterPtr param = &params[i];

        if (STREQ(param->field, VIR_DOMAIN_NUMA_MODE)) {
            mode = param->value.i;

            if (mode < 0 || mode >= VIR_DOMAIN_NUMATUNE_MEM_LAST) {
                virReportError(VIR_ERR_INVALID_ARG,
                               _("unsupported numatune mode: '%1$d'"), mode);
                goto cleanup;
            }

        } else if (STREQ(param->field, VIR_DOMAIN_NUMA_NODESET)) {
            if (virBitmapParse(param->value.s, &nodeset,
                               VIR_DOMAIN_CPUMASK_LEN) < 0)
                goto cleanup;

            if (virBitmapIsAllClear(nodeset)) {
                virReportError(VIR_ERR_OPERATION_INVALID,
                               _("Invalid nodeset of 'numatune': %1$s"),
                               param->value.s);
                goto cleanup;
            }
        }
    }

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjGetDefs(vm, flags, &def, &persistentDef) < 0)
        goto endjob;

    if (def) {
        if (!driver->privileged) {
            virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                           _("NUMA tuning is not available in session mode"));
            goto endjob;
        }

        if (!virCgroupHasController(priv->cgroup, VIR_CGROUP_CONTROLLER_CPUSET)) {
            virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                           _("cgroup cpuset controller is not mounted"));
            goto endjob;
        }

        if (mode != -1 &&
            virDomainNumatuneGetMode(def->numa, -1, &config_mode) == 0 &&
            config_mode != mode) {
            virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                           _("can't change numatune mode for running domain"));
            goto endjob;
        }

        if (nodeset &&
            chDomainSetNumaParamsLive(vm, nodeset) < 0)
            goto endjob;

        if (virDomainNumatuneSet(def->numa,
                                 def->placement_mode ==
                                 VIR_DOMAIN_CPU_PLACEMENT_MODE_STATIC,
                                 -1, mode, nodeset) < 0)
            goto endjob;

        if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0)
            goto endjob;
    }

    if (persistentDef) {
        if (virDomainNumatuneSet(persistentDef->numa,
                                 persistentDef->placement_mode ==
                                 VIR_DOMAIN_CPU_PLACEMENT_MODE_STATIC,
                                 -1, mode, nodeset) < 0)
            goto endjob;

        if (virDomainDefSave(persistentDef, driver->xmlopt, cfg->configDir) < 0)
            goto endjob;
    }

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chNodeGetMemoryStats(virConnectPtr conn,
                     int cellNum,
                     virNodeMemoryStatsPtr params,
                     int *nparams,
                     unsigned int flags)
{
    virCheckFlags(0, -1);

    if (virNodeGetMemoryStatsEnsureACL(conn) < 0)
        return -1;

    return virHostMemGetStats(cellNum, params, nparams);
}

static int
chConnectDomainEventRegisterAny(virConnectPtr conn,
                                virDomainPtr dom,
                                int eventID,
                                virConnectDomainEventGenericCallback callback,
                                void *opaque,
                                virFreeCallback freecb)
{
    virCHDriver *driver = conn->privateData;
    int ret = -1;

    if (virConnectDomainEventRegisterAnyEnsureACL(conn) < 0)
        return -1;

    if (virDomainEventStateRegisterID(conn,
                                      driver->domainEventState,
                                      dom, eventID,
                                      callback, opaque, freecb, &ret) < 0)
        ret = -1;

    return ret;
}


static int
chConnectDomainEventDeregisterAny(virConnectPtr conn,
                                  int callbackID)
{
    virCHDriver *driver = conn->privateData;

    if (virConnectDomainEventDeregisterAnyEnsureACL(conn) < 0)
        return -1;

    if (virObjectEventStateDeregisterID(conn,
                                        driver->domainEventState,
                                        callbackID, true) < 0)
        return -1;

    return 0;
}

static int
chDomainInterfaceAddresses(virDomain *dom,
                           virDomainInterfacePtr **ifaces,
                           unsigned int source,
                           unsigned int flags)
{
    virDomainObj *vm = NULL;
    int ret = -1;

    virCheckFlags(0, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainInterfaceAddressesEnsureACL(dom->conn, vm->def, source) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto cleanup;

    switch (source) {
    case VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_LEASE:
        ret = virDomainNetDHCPInterfaces(vm->def, ifaces);
        break;

    case VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_ARP:
        ret = virDomainNetARPInterfaces(vm->def, ifaces);
        break;

    default:
        virReportError(VIR_ERR_ARGUMENT_UNSUPPORTED,
                       _("Unsupported IP address data source %1$d"),
                       source);
        break;
    }

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

/*******************************************************************
 * Migration Protocol Version 3
 *******************************************************************/

static char *
chDomainMigrateBegin3(virDomainPtr domain,
                      const char *xmlin,
                      char **cookieout,
                      int *cookieoutlen,
                      unsigned long flags,
                      const char *dname,
                      unsigned long resource G_GNUC_UNUSED)
{
    virDomainObj *vm;
    char *xml = NULL;
    virCHDriver *driver = domain->conn->privateData;
    g_autoptr(chMigrationCookie) migration_cookie = NULL;
    g_auto(virBuffer) buf = VIR_BUFFER_INITIALIZER;

    VIR_INFO("chDomainMigrateBegin3 %p %s %p %p %lu %s",
              domain, xmlin, cookieout, cookieoutlen, flags, dname);

    if (!(flags & VIR_MIGRATE_PEER2PEER)) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("Only Peer2Peer migration is supported"));
        return NULL;
    }

    if (!(vm = virCHDomainObjFromDomain(domain)))
        return NULL;

    DBG("begin migrating domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainMigrateBegin3EnsureACL(domain->conn, vm->def) < 0) {
        virDomainObjEndAPI(&vm);
        return NULL;
    }

    // Copied from libxl_migration.c:386
    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (cookieout && cookieoutlen) {
        if (!(migration_cookie = chMigrationCookieNew(vm->def))) {
            goto cleanup;
        }

        if (chMigrationCookieXMLFormat(&buf, migration_cookie) < 0) {
            goto cleanup;
        }
        *cookieoutlen = virBufferUse(&buf) + 1;
        *cookieout = virBufferContentAndReset(&buf);

        VIR_DEBUG("cookielen=%d cookie=%s", *cookieoutlen, *cookieout);
    }

    xml = virDomainDefFormat(vm->def, driver->xmlopt, VIR_DOMAIN_DEF_FORMAT_SECURE);

    if (xml) {
        VIR_INFO("chDomainMigrateBegin3 success. xml: %s", xml);
        goto cleanup;
    }

    return NULL;
 cleanup:
    virDomainObjEndAPI(&vm);
    return xml;
}

static char *
chDomainMigrateBegin3Params(virDomainPtr domain,
                              virTypedParameterPtr params,
                              int nparams,
                              char **cookieout,
                              int *cookieoutlen,
                              unsigned int flags)
{
    const char *xmlin = NULL;
    const char *dname = NULL;

    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_XML,
                                &xmlin) < 0 ||
        virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_NAME,
                                &dname) < 0)
        return NULL;

    return chDomainMigrateBegin3(domain, xmlin, cookieout, cookieoutlen, flags, dname, 0);
}

static
virDomainDef *
chMigrationAnyPrepareDef(virCHDriver *driver,
                           const char *dom_xml,
                           const char *dname)
{
    virDomainDef *def;

    if (!dom_xml) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("no domain XML passed"));
        return NULL;
    }

    if (!(def = virDomainDefParseString(dom_xml, driver->xmlopt,
                                        NULL,
                                        VIR_DOMAIN_DEF_PARSE_INACTIVE)))
        goto cleanup;

    if (dname) {
        g_free(def->name);
        def->name = g_strdup(dname);
    }

 cleanup:
    return def;
}

struct virCHMigrationCleanupOpaque {
    virThread *thr;
};

static void
virCHMigrationCleanupFree(void *opaque)
{
    struct virCHMigrationCleanupOpaque *data = opaque;
    VIR_FREE(data);
}

static void
virCHMigrationCallback(int timer, void *opaque)
{
    struct virCHMigrationCleanupOpaque *data = opaque;

    /* one-shot */
    virEventRemoveTimeout(timer);

    if (data->thr) {
        virThreadJoin(data->thr);
        VIR_FREE(data->thr);
    }
}

static void
chDomainMigrateFinish3LocalFailure(char* dname, virCHDriver *driver)
{
    virCHDomainObjPrivate *priv = NULL;
    virDomainObj *vm = NULL;
    struct virCHMigrationCleanupOpaque *cleanup;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);

    vm = virDomainObjListFindByName(driver->domains, dname);
    if (!vm) {
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching name '%1$s'"), dname);
        return;
    }
    priv = vm->privateData;

    cleanup = g_new0(struct virCHMigrationCleanupOpaque, 1);
    cleanup->thr = g_steal_pointer(&priv->migrationDstReceiveThr);

    DBG("Migration for VM %s was unsuccessful, killing CHV process", dname);

    if (virCHProcessKill(driver, vm, VIR_DOMAIN_SHUTOFF_DESTROYED) < 0) {
        VIR_WARN("Unable to terminate cloud-hypervisor");
    }

    virCHDomainMigrationDstFreeArgs(priv);

    virDomainObjRemoveTransientDef(vm);

    if (virDomainDeleteConfig(cfg->stateDir, cfg->autostartDir, vm) < 0) {
        VIR_WARN("Unable to delete stateDir config");
    }
    if (virDomainDeleteConfig(cfg->configDir, cfg->autostartDir, vm) < 0) {
        VIR_WARN("Unable to delete configDir config");
    }

    virCHDomainRemoveInactive(driver, vm);

    virDomainObjEndAsyncJob(vm);
    virDomainObjEndAPI(&vm);

    // We must defer freeing migrationDstReceiveThr here because we are currently executing
    // directly inside this thread. Instead, defer the cleanup via a timer callback
    // which joins on the thread handle and performs the cleanup after the thread has
    // terminated.
    if (virEventAddTimeout(0, virCHMigrationCallback, cleanup, virCHMigrationCleanupFree) <= 0) {
         VIR_WARN("Unable to add cleanup callback. Memory will be leaked");
    }
}

static void
chDoMigrateDstReceive(void *opaque)
{
    chMigrationDstArgs *args = opaque;
    virCHDomainObjPrivate *priv = args->priv;
    g_autofree char* rcv_uri = NULL;
    virDomainObj* vm = NULL;

    DBG("Migration thread executing");
    if (!priv) {
        VIR_ERROR(_("Priv is not set"));
        args->success = false;
        return;
    }
    if (!priv->monitor) {
        VIR_ERROR(_("VMs monitor not initialized"));
        args->success = false;
        return;
    }
    if (!priv->monitor->vm) {
        VIR_ERROR(_("monitor->vm not set"));
        args->success = false;
        return;
    }

    vm = priv->monitor->vm;

    rcv_uri = g_strdup_printf("tcp:0.0.0.0:%d", args->port);

    if (virCHMonitorMigrationReceive(priv->monitor,
                                     rcv_uri,
                                     priv->monitor->vm->def,
                                     args->driver,
                                     &args->cond,
                                     args->tcp_serial_url,
                                     args->use_tls,
                                     args->cells) < 0) {
        DBG("Migration receive failed.");
        args->success = false;
        chDomainMigrateFinish3LocalFailure(vm->def->name, args->driver);
        return;
    }

    DBG("Migration thread finished its duty");
    args->success = true;
}

static virURI *
chMigrationAnyParseURI(const char *uri, bool *wellFormed)
{
    char *tmp = NULL;
    virURI *parsed;

    /* For compatibility reasons tcp://... URIs are sent as tcp:...
     * We need to transform them to a well-formed URI before parsing. */
    if (STRPREFIX(uri, "tcp:") && !STRPREFIX(uri + 4, "//")) {
        tmp = g_strdup_printf("tcp://%s", uri + 4);
        uri = tmp;
    }

    parsed = virURIParse(uri);
    if (parsed && wellFormed)
        *wellFormed = !tmp;
    VIR_FREE(tmp);

    return parsed;
}

static int chMigrationJobStart(virDomainObj *vm,
                               virDomainAsyncJob job)
{
    virDomainJobOperation op;
    unsigned long long mask;

    if (chDomainHasBlockjob(vm)) {
        virReportError(VIR_ERR_OPERATION_INVALID, "%s",
                       _("domain has active block job"));
        return -1;
    }

    if (vm->job->asyncJob == VIR_ASYNC_JOB_MIGRATION_IN ||
        vm->job->asyncJob == VIR_ASYNC_JOB_MIGRATION_OUT) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                       _("another migration job is already running for domain '%1$s'"),
                       vm->def->name);
        return -1;
    }

    if (vm->job) {
        // I don't know where this member is set for QEMU, but with CH we ran
        // into a nullptr exception when trying to access some member of
        // `jobDataPrivateCb`.
        // As far as I can see, we do not require setting these callbacks and
        // we can avoid the exception by setting the whole member to NULL.
        // vm->job->jobDataPrivateCb = NULL;
        g_free(vm->job->jobDataPrivateCb);
        vm->job->jobDataPrivateCb = NULL;
    }

    if (job == VIR_ASYNC_JOB_MIGRATION_IN) {
        op = VIR_DOMAIN_JOB_OPERATION_MIGRATION_IN;
        mask = VIR_JOB_NONE;
    } else {
        op = VIR_DOMAIN_JOB_OPERATION_MIGRATION_OUT;
        mask = VIR_JOB_DEFAULT_MASK |
               JOB_MASK(VIR_JOB_MIGRATION_OP);
    }
    mask |= JOB_MASK(VIR_JOB_MODIFY_MIGRATION_SAFE);

    if (virDomainObjBeginAsyncJob(vm, job, op, 0) < 0)
        return -1;

    return 0;
}

/**
 * Runs on the destination and prepares the empty cloud hypervisor process to
 * receive the migration.
 * Allocates some tcp port number to use as a migration channel.
 */
static int
chDomainMigratePrepare3(virConnectPtr dconn,
                        const char *cookiein,
                        int cookieinlen,
                        char **cookieout,
                        int *cookieoutlen,
                        const char *uri_in,
                        char **uri_out,
                        unsigned long flags,
                        const char *dname,
                        unsigned long resource G_GNUC_UNUSED,
                        const char *dom_xml)
{
    virCHDriver *driver = dconn->privateData;
    virDomainObj *vm = NULL;
    virCHDomainObjPrivate *priv = NULL;
    chMigrationDstArgs *args = g_new0(chMigrationDstArgs, 1);
    unsigned short port = 0;
    g_autofree char *server_addr = NULL;
    const char *threadname = "mig-ch";
    virDomainDef *def = NULL;
    g_autoptr(virDomainDef) vmdef = NULL;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    int rc = -1;
    const char *incFormat = "%s:%s:%d"; // seems to differ for AF_INET6
    g_autoptr(chMigrationCookie) migration_cookie = NULL;

    DBG("%p %s %u %p %p %s %p %lu %s %s",
        dconn, cookiein, cookieinlen, cookieout, cookieoutlen, uri_in, uri_out, flags, dname, dom_xml);

    if (uri_out)
        *uri_out = NULL;

    if (!(def = chMigrationAnyPrepareDef(driver, dom_xml, dname))) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("Failed to prepare domain def"));
        rc = -1;
        goto err_cleanup_args;
    }

    if (virDomainMigratePrepare3EnsureACL(dconn, def) < 0) {
        rc = -1;
        goto err_cleanup_def;
    }

    VIR_INFO("Got DomainDef prepared successfully");

    if (virPortAllocatorAcquire(driver->migrationPorts, &port) < 0) {
        rc = -1;
        goto err_cleanup_def;
    }
    VIR_DEBUG("Got port %i", port);

    // The dname contains the server address (e.g. IP address) that got passed
    // to the libvirt API. This is the correct target address for the
    // migration. If we haven't got one here, we use the hostname instead.
    if (uri_in) {
        server_addr = g_strdup_printf("%s", uri_in);
    } else if ((server_addr = virGetHostname()) == NULL) {
        rc = -1;
        goto err_cleanup_port_alloc;
    }

    migration_cookie = chMigrationCookieParse(cookiein, cookieinlen);
    if (cookiein && !migration_cookie) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Migration cookie parsing failed"));
        rc = -1;
        goto err_cleanup_port_alloc;
    }

    if (migration_cookie){
        if (migration_cookie->nnets != def->nnets) {
            virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                           _("Number of network devices in migration cookie and migration XML does not match"));
            rc = -1;
            goto err_cleanup_port_alloc;
        }
        for (size_t i = 0; i < migration_cookie->nnets; i++) {
            if (migration_cookie->net[i].alias) {
                if (def->nets[i]->info.alias) {
                    if (STRNEQ_NULLABLE(def->nets[i]->info.alias, migration_cookie->net[i].alias)) {
                        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                                       _("Mismatch between migration cookie and migration XML for network alias"));
                        rc = -1;
                        goto err_cleanup_port_alloc;
                    }
                } else {
                    def->nets[i]->info.alias = g_strdup(migration_cookie->net[i].alias);
                }
            } else {
                if (def->nets[i]->info.alias) {
                    virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                                   _("Mismatch between migration cookie and migration XML for network alias"));
                    rc = -1;
                    goto err_cleanup_port_alloc;
                }
            }
        }
    }

    if (chMigrationCookieApplyDiskAliases(migration_cookie, def) < 0) {
        rc = -1;
        goto err_cleanup_port_alloc;
    }

    if (!(vm = virDomainObjListAdd(driver->domains, &def,
                                   driver->xmlopt,
                                   VIR_DOMAIN_OBJ_LIST_ADD_LIVE |
                                   VIR_DOMAIN_OBJ_LIST_ADD_CHECK_LIVE,
                                   NULL)))
    {
        // This error path can be triggered if a new migration is initiated
        // immediately after a previous migration of the same VM failed and
        // `chDomainMigrateFinish3LocalFailure()` has not yet completed.
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Could not add Domain Obj to List"));
        DBG("Cleanup of previous (cancelled or failed) migration of %s likely not finished yet", dname);
        rc = -1;
        goto err_cleanup_port_alloc;
    }

    if (chMigrationJobStart(vm, VIR_ASYNC_JOB_MIGRATION_IN) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Could not begin async migration job"));
        rc = -1;
        goto err_cleanup_vm_list;
    }

    if (virCHProcessInit(driver, vm) < 0) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("Failed to init cloud-hypervisor process"));
        DBG("Could not init process");
        rc = -1;
        goto err_cleanup_job_start;
    }

    DBG("Try creating migration thread for domain: %s", vm->def->name);

    if (virMutexInit(&args->mutex) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Failed to initialize mutex"));
        rc = -1;
        goto err_cleanup_process_init;
    }

    if (virCondInit(&args->cond) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("Failed to initialize condition variable"));
        rc = -1;
        goto err_cleanup_mutex_init;
    }

    priv = vm->privateData;
    // Caution: We have cyclic dependency between args and priv!
    priv->args = args;
    args->priv = priv;
    // CH resumes the guest on its own. Set before any vm:resumed can arrive.
    priv->runningReason = VIR_DOMAIN_RUNNING_MIGRATED;

    args->cells = NULL;
    args->driver = driver;
    args->port = port;
    args->success = false;
    args->tcp_serial_url = NULL;
    args->use_tls = flags & VIR_MIGRATE_TLS;

    if (vm->def->nserials > 0 &&
        vm->def->serials[0]->source->type == VIR_DOMAIN_CHR_TYPE_TCP) {
        args->tcp_serial_url = g_strdup_printf("%s:%s",
                                               vm->def->serials[0]->source->data.tcp.host,
                                               vm->def->serials[0]->source->data.tcp.service);
    }

    if (vm->def->numa) {
        args->cells = virJSONValueNewObject();
        if (virCHMonitorBuildMemoryZonesJson(args->cells, vm->def) != 0) {
            virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                           _("Failed to process NUMA info"));
            DBG("failed to process numa info");
            rc = -1;
            goto err_cleanup_cells;
        }
    }

    // VM receiving is blocking which we cannot do here, because it would block
    // the Libvirt migration protocol.
    // Prepare a thread to receive the migration data
    // VIR_FREE(priv->migrationDstReceiveThr);
    priv->migrationDstReceiveThr = g_new0(virThread, 1);
    if (virThreadCreateFull(priv->migrationDstReceiveThr, true,
                            chDoMigrateDstReceive,
                            threadname,
                            false,
                            args) < 0) {
        virReportError(VIR_ERR_OPERATION_FAILED, "%s",
                       _("Failed to create thread for receiving migration data"));
        rc = -1;
        goto err_cleanup_thread;
    }

    DBG("Finished creating migration thread");

    if (virCondWait(&args->cond, &args->mutex) < 0) {
        DBG("CondWait returned failure. Keep going.");
    }

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    if (flags & VIR_MIGRATE_PERSIST_DEST) {
        DBG("persist domain on receiving side");
        if (virDomainDefSave(vm->newDef ? vm->newDef : vm->def,
                            driver->xmlopt, cfg->configDir) < 0) {
            DBG("Failed to persist domain on receiving side");
        }
    }

    // Do this last to prevent cleanup in error case.
    *uri_out = g_strdup_printf(incFormat, "tcp", server_addr, port);
    VIR_DEBUG("uri out %s", *uri_out);

    rc = 0;
    DBG("Fin migrationPrepare");

    goto cleanup;

 err_cleanup_thread:
    VIR_FREE(priv->migrationDstReceiveThr);

 err_cleanup_cells:
    if (args->cells) {
        virJSONValueFree(args->cells);
    }
    virCondDestroy(&args->cond);

 err_cleanup_mutex_init:
    virMutexDestroy(&args->mutex);

 err_cleanup_process_init:
    virCHProcessStop(driver, vm, VIR_DOMAIN_SHUTOFF_CRASHED);

 err_cleanup_job_start:
    virDomainObjEndAsyncJob(vm);

 err_cleanup_vm_list:
    virDomainObjListRemove(driver->domains, vm);

 err_cleanup_port_alloc:
    if (virPortAllocatorRelease(port) < 0) {
        DBG("Failed to release port %d for migration in cleanup path", port);
    }
    else {
        DBG("Released port %d as migration couldn't be prepared!", port);
    }

 err_cleanup_def:
    g_clear_pointer(&def, virDomainDefFree);

 err_cleanup_args:
    if (priv) {
        priv->args = NULL;
    }

    if (args->tcp_serial_url) {
        VIR_FREE(args->tcp_serial_url);
    }
    VIR_FREE(args);

 cleanup:
    if (vm != NULL) {
        // Required by virDomainObjListAddLocked()
        virDomainObjEndAPI(&vm);
    }
    return rc;
}

static int
chDomainMigratePrepare3Params(virConnectPtr dconn,
                                virTypedParameterPtr params,
                                int nparams,
                                const char *cookiein,
                                int cookieinlen,
                                char **cookieout,
                                int *cookieoutlen,
                                char **uri_out,
                                unsigned int flags)
{

    const char *dom_xml = NULL;
    const char *dname = NULL;
    const char *uri_in = NULL;
    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_XML,
                                &dom_xml) < 0 ||
        virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_NAME,
                                &dname) < 0 ||
        virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_URI,
                                &uri_in) < 0)
        return -1;

    return chDomainMigratePrepare3(dconn, cookiein, cookieinlen, cookieout, cookieoutlen, uri_in, uri_out, flags, dname, 0, dom_xml);
}

static void
chDomainEventEmitJobCompleted(virDomainObj *vm,
                              virDomainJobOperation operation)
{
    virCHDomainObjPrivate *priv = CH_DOMAIN_PRIVATE(vm);
    virObjectEvent *event;
    virTypedParameterPtr params = NULL;
    int nparams = 0;
    int type = VIR_DOMAIN_JOB_NONE;

    VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
        if (chDomainMigrationJobDataToParams(&priv->migrationStats,
                                             operation,
                                             &type, &params, &nparams) < 0) {
            DBG("Could not get stats for completed job: domain %s",
                     vm->def->name);
        }
    }

    event = virDomainEventJobCompletedNewFromObj(vm, params, nparams);
    virObjectEventStateQueue(priv->driver->domainEventState, event);
}

static int
chDomainMigrateConfirm3(virDomainPtr domain,
                        const char *cookiein,
                        int cookieinlen,
                        unsigned long flags,
                        int cancelled)
{
    virCHDriver *driver = domain->conn->privateData;
    virObjectEvent *event = NULL;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(domain->conn->privateData);
    virDomainObj *vm;

    VIR_INFO("chDomainMigrateConfirm3 %p %s %d %lu %d",
              domain, cookiein, cookieinlen, flags, cancelled);

    if (!(vm = virCHDomainObjFromDomain(domain)))
        return -1;

    DBG("confirm migration domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainMigrateConfirm3EnsureACL(domain->conn, vm->def) < 0) {
        virDomainObjEndAPI(&vm);
        return -1;
    }

    // Following call deletes network devices, cgroups and stops the cloud
    // hypervisor process
    virCHProcessStop(driver, vm, VIR_DOMAIN_SHUTOFF_MIGRATED);

    if (flags & VIR_MIGRATE_UNDEFINE_SOURCE) {

        virDomainDeleteConfig(cfg->configDir, cfg->autostartDir, vm);
        vm->persistent = 0;
    }

    virCHDomainRemoveInactive(driver, vm);

    event = virDomainEventLifecycleNewFromObj(vm, VIR_DOMAIN_EVENT_STOPPED,
                                              VIR_DOMAIN_EVENT_STOPPED_MIGRATED);

    virDomainObjEndJob(vm);
    virObjectEventStateQueue(driver->domainEventState, event);

    if (!cancelled)
        chDomainEventEmitJobCompleted(vm, VIR_DOMAIN_JOB_OPERATION_MIGRATION_OUT);

    virDomainObjEndAPI(&vm);
    return 0;
}

static int
chDomainMigrateConfirm3Params(virDomainPtr domain,
                                virTypedParameterPtr /*params*/,
                                int /*nparams*/,
                                const char *cookiein,
                                int cookieinlen,
                                unsigned int flags,
                                int cancelled)
{
    return chDomainMigrateConfirm3(domain, cookiein, cookieinlen, flags, cancelled);
}

/**
 * Try to detect if a migration destination targets the current host, thus a
 * migration to itself.
 *
 * Note: This function still misses self migrations expresses via IP addresses.
 */
static bool
chIsSelfMigration(virURI* desturi)
{
    g_autofree char *localHost = NULL;
    g_autofree char *destHost = NULL;

    if (!desturi || !desturi->server)
        return false;

    localHost = virGetHostname();
    if (!localHost)
        return false;

    destHost = g_strdup(desturi->server);

    // Normalize both (resolve "localhost" to actual hostname)
    if (STREQ(destHost, "localhost") || STREQ(destHost, "127.0.0.1"))
        destHost = virGetHostname();

    if (STREQ(localHost, destHost))
        return true;

    return false;
}

/**
 * Retrieve the current migration stats and sync them into the shared member.
 * Makes sure access to the shared progress is properly locked.
 */
static
int virCHRetrieveAndSyncMigrationProgress(virCHDomainObjPrivate *priv)
{
    chMigrationProgress progress = {0};

    if (chMonitorJSONGetMigrationStatsReply(priv->monitor, &progress) < 0) {
        DBG("Could not retrieve migration stats");
        return -1;
    }

    VIR_WITH_MUTEX_LOCK_GUARD(&priv->migrationStatsMutex) {
        priv->migrationStats = progress;
    }

    return 0;
}

/**
 * The Cloud Hypervisor API 'send_migration' API call returns immediately. The
 * 'virsh migrate' call must block until the live migration is finished.
 * Therefore, we wait in a loop and poll the migration status (and statistics)
 * frequently.
 * The statistics are passed to a shared buffer and are read when the user
 * calls 'virsh domjobinfo' during a migration.
 * Further, we unlock the VM lock here to allow parallel **reading** libvirt
 * API calls (e.g. virsh list) to get the VM lock. We are protected from
 * modifying API calls by the async job that is active during the whole
 * migration.
 */
static int virCHMonitorWaitForMigrationCompletion(virDomainObj *vm)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    int rc = -1;

    /* See qemuDomainObjEnterMonitorAsync for how qemu handles unlocking the
     * VM in case of migration. We are guarded by the job lock that is active
     * during the whole migration procedure. This prevents any modifying API
     * calls to the domain.
     */
    virObjectUnlock(vm);
    while(1) {
        if (virCHRetrieveAndSyncMigrationProgress(priv) < 0) {
            DBG("Waiting for migration to finish failed because migration stats "
                "could not be retrieved. (VM: %s)", vm->def->name);
            goto out;
        }

        switch (priv->migrationStats.state) {
        case VIR_CH_MIGRATION_PROGRESS_STATE_ONGOING:
            g_usleep(100 * 1000); // wait 100ms
            continue;
        case VIR_CH_MIGRATION_PROGRESS_STATE_FINISHED:
            DBG("Migration finished successfully! (VM: %s)", vm->def->name);
            rc = 0;
            goto out;
        case VIR_CH_MIGRATION_PROGRESS_STATE_CANCELLED:
            DBG("Migration cancelled! (VM: %s)", vm->def->name);
            rc = -1;
            goto out;
        case VIR_CH_MIGRATION_PROGRESS_STATE_FAILED:
            DBG("Migration failed! (VM: %s) reason: %s", vm->def->name, priv->migrationStats.error_msg);
            rc = -1;
            goto out;
        case VIR_CH_MIGRATION_PROGRESS_STATE_INVALID:
        case VIR_CH_MIGRATION_PROGRESS_STATE_LAST:
            DBG("Unexpected migration state: %u (VM: %s)", priv->migrationStats.state, vm->def->name);
            rc = -1;
            goto out;
        };
    }

out:
    virObjectLock(vm);
    return rc;
}

static int virConnectCredType[] = {
    VIR_CRED_AUTHNAME,
    VIR_CRED_PASSPHRASE,
};


static virConnectAuth virConnectAuthConfig = {
    .credtype = virConnectCredType,
    .ncredtype = G_N_ELEMENTS(virConnectCredType),
};

static int
chDomainMigratePerform3Impl(virDomainObj *vm,
                            virCHDriver *driver,
                            const char *xmlin,
                            const char *dconnuri,
                            const char *uri,
                            const char *cookiein,
                            int cookieinlen,
                            char **cookieout,
                            int *cookieoutlen,
                            unsigned long flags,
                            const char *dname,
                            unsigned parallel_connections,
                            bool use_tls)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autofree char *id = NULL;
    g_autoptr(virConnect) dconn = NULL;
    g_autoptr(virURI) uri_parsed = NULL;
    g_autofree char *uri_out = NULL;
    g_autofree char *dom_xml = NULL;
    g_autofree char *source_xml = NULL;
    virDomainPtr ddomain = NULL;
    int rc = -1;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);

    DBG("chDomainMigratePerform3Impl %s %s %s %lu %s %u %s",
        xmlin, dconnuri, uri, flags, dname, parallel_connections, use_tls ? "true" : "false");

    DBG("migrating domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (!priv->monitor) {
        VIR_ERROR(_("VMs monitor not initialized"));
        return -1;
    }

    if (chMigrationJobStart(vm, VIR_ASYNC_JOB_MIGRATION_OUT) < 0) {
        DBG("Could not begin async migration job");
        return -1;
    }

    /**
     * If the dconnuri is set we are (most likely) in the P2P/direct case. In this
     * case, the libvirt migration protocol (begin, prepare, perform, finish,
     * confirm) is not handled by libvirt, but must be driven by us.
     * Libvirt only calls the perform API call and the rest must be done in this function.
     * We can obtain a connection to the remote libvirt via the
     * `virConnectOpenAuth` call and call all the migration functions in the
     * right order from here.
     */
    if (dconnuri) {
        g_autoptr(virURI) dest_uri = virURIParse(dconnuri);
        DBG("Got dconnuri. Probably p2p/direct migration. Do special extra handling");

        if (chIsSelfMigration(dest_uri)) {
            virReportError(VIR_ERR_INVALID_ARG, "%s",
                        _("Cannot migrate to the same host"));
            rc = -1;
            goto cleanup;
        }

        source_xml = virDomainDefFormat(vm->def, driver->xmlopt, VIR_DOMAIN_DEF_FORMAT_SECURE);

        /* The caller of the migration is able to specify a domain XML
         * description used for the domain on the destination side. This is
         * required e.g. to adapt some ip or port binding in the TCP serial
         * configuration. */
        if (xmlin) {
            /* dom_xml will be cleaned up by us but the caller expects to cleanup xmlin. */
            dom_xml = g_strdup(xmlin);
        } else {
            dom_xml = g_strdup(source_xml);
        }

        DBG("Source domain configuration: \n%s\n", source_xml);
        DBG("Target domain configuration: \n%s\n", dom_xml);

        dconn = virConnectOpenAuth(dconnuri, &virConnectAuthConfig, 0);

        if (dconn == NULL) {
            DBG("Could not open connection to remote libvirt daemon");
            rc = -1;
            goto cleanup;
        }

        if (virConnectSetKeepAlive(dconn, 5 /* interval */, 5 /* timeout */) < 0) {
            DBG("Unable to set KeepAlive timeout");
        }

        if (!(uri_parsed = chMigrationAnyParseURI(dconnuri, NULL))) {
            DBG("Parse dconnuri failed.");
        }

        // Set the cookie if there is none.
        if (!cookiein && !cookieinlen) {
            g_autoptr(chMigrationCookie) migration_cookie = NULL;
            g_auto(virBuffer) buf = VIR_BUFFER_INITIALIZER;
            g_autofree char *custom_cookiein = NULL;
            int custom_cookieinlen = 0;

            if (!(migration_cookie = chMigrationCookieNew(vm->def))) {
                goto cleanup;
            }

            if (chMigrationCookieXMLFormat(&buf, migration_cookie) < 0) {
                goto cleanup;
            }
            custom_cookieinlen = virBufferUse(&buf) + 1;
            custom_cookiein = virBufferContentAndReset(&buf);

            DBG("custom_cookieinlen=%d custom_cookiein=%s", custom_cookieinlen, custom_cookiein);
            if (dconn->driver->domainMigratePrepare3(dconn, custom_cookiein, custom_cookieinlen,
                                                     cookieout, cookieoutlen,
                                                     uri_parsed ? uri_parsed->server : NULL,
                                                     &uri_out, flags, dname,
                                                     0 /* bandwidth */, dom_xml) < 0) {
                DBG("Failed to prepare migration.");
                rc = -1;
                goto cleanup;
            }
        } else {
            if (dconn->driver->domainMigratePrepare3(dconn, cookiein, cookieinlen,
                                                     cookieout, cookieoutlen,
                                                     uri_parsed ? uri_parsed->server : NULL,
                                                     &uri_out, flags, dname,
                                                     0 /* bandwidth */, dom_xml) < 0) {
                DBG("Failed to prepare migration.");
                rc = -1;
                goto cleanup;
            }
        }

        DBG("Got uri_out that will be used for CHV migration: %s", uri_out);
        uri = uri_out;
    }

    if (virCHMonitorMigrationSend(priv->monitor, uri, parallel_connections, use_tls, driver->config->migrateTLSx509certdir) < 0) {
        DBG("Migration send failed.");
        // We cannot call domainMigrateFinish3 here because we don't know what happended. If the network has failed, our RPC call will
        // never reach the destination side. Instead, let the receiver clean it up (see chDomainMigrateFinish3LocalFailure).
        rc = -1;
        goto cleanup;
    }

    if (virCHMonitorWaitForMigrationCompletion(vm) < 0) {
        DBG("Waiting for migration to complete failed");
        // Same as above. We don't know what happened, it is the receivers responsibility to do the proper cleanup.
        rc = -1;
        goto cleanup;
    }

    rc = 0;

    if (dconnuri) {
        DBG("P2P: Call finish on remote context");
        ddomain = dconn->driver->domainMigrateFinish3(dconn, dname ? dname : vm->def->name,
                                                      NULL, 0, NULL, NULL, NULL, uri, flags, 0);

        DBG("P2P: Call confirm on our context");

        // Instead of calling DomainMigrateConfirm3 here, we reimplement the
        // interesting part. We do so, because we have observed some strange
        // locking issues and removing the domain infinitely hang.
        // We probably want to call some function that is also called from
        // chDomainMigrateConfirm3 here which implements the right logic.
        // chDomainMigrateConfirm3(dom, cookiein, cookieinlen, flags, 0);

        virCHProcessStop(driver, vm, VIR_DOMAIN_SHUTOFF_MIGRATED);

        if (virDomainDeleteConfig(cfg->stateDir, cfg->autostartDir, vm) < 0) {
            DBG("Failed to delete transient config");
        }
        if (flags & VIR_MIGRATE_UNDEFINE_SOURCE) {
            virDomainDeleteConfig(cfg->configDir, cfg->autostartDir, vm);
            vm->persistent = 0;
        }

        if (!virDomainObjIsActive(vm)) {
            virCHDomainRemoveInactive(driver, vm);
        }

        virDomainObjEndAsyncJob(vm);

        if (ddomain) {
            virObjectEvent *event = virDomainEventLifecycleNewFromObj(vm,
                                                                      VIR_DOMAIN_EVENT_STOPPED,
                                                                      VIR_DOMAIN_EVENT_STOPPED_MIGRATED);

            virObjectEventStateQueue(driver->domainEventState, event);
            chDomainEventEmitJobCompleted(vm, VIR_DOMAIN_JOB_OPERATION_MIGRATION_OUT);
        }

        virObjectUnref(ddomain);
        DBG("P2P: Migration finished");
        return 0;
    }

cleanup:
    virDomainObjEndAsyncJob(vm);

    return rc;
}

static int
chDomainMigratePerform3(virDomainPtr dom,
                        const char *xmlin,
                        const char *cookiein,
                        int cookieinlen,
                        char **cookieout,
                        int *cookieoutlen,
                        const char *dconnuri,
                        const char *uri,
                        unsigned long flags,
                        const char *dname,
                        unsigned long resource)
{
    virDomainObj *vm;
    virCHDriver *driver = dom->conn->privateData;
    int rc = -1;

    VIR_INFO("chDomainMigratePerform3 %p %s %s %u %p %p %s %s %lu %s %lu",
              dom, xmlin, cookiein, cookieinlen, cookieout, cookieoutlen, dconnuri, uri, flags, dname, resource);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    DBG("perform migrating domain: name=%s,title=%s", vm->def->name, vm->def->title);

    if (virDomainMigratePerform3EnsureACL(dom->conn, vm->def) < 0) {
        rc = -1;
        goto cleanup;
    }

    rc = chDomainMigratePerform3Impl(vm,
                                     driver,
                                     xmlin,
                                     dconnuri,
                                     uri,
                                     cookiein,
                                     cookieinlen,
                                     cookieout,
                                     cookieoutlen,
                                     flags,
                                     dname,
                                     1,
                                    false);

cleanup:
    virDomainObjEndAPI(&vm);
    return rc;
}

static int
chDomainMigratePerform3Params(virDomainPtr dom,
                              const char *dconnuri,
                              virTypedParameterPtr params,
                              int nparams,
                              const char *cookiein,
                              int cookieinlen,
                              char **cookieout,
                              int *cookieoutlen,
                              unsigned int flags)
{
    const char *dname = NULL;
    const char *xmlin = NULL;
    const char *uri = NULL;
    int parallel_connections = 1;
    virDomainObj *vm;
    virCHDriver *driver = dom->conn->privateData;
    int rc = -1;
    bool use_tls = false;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainMigratePerform3ParamsEnsureACL(dom->conn, vm->def) < 0) {
        rc = -1;
        goto error;
    }

    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_URI,
                                &uri) < 0) {
        rc = -1;
        goto error;
    }

    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_NAME,
                                &dname) < 0) {
        rc = -1;
        goto error;
    }

    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_XML,
                                &xmlin) < 0) {
        rc = -1;
        goto error;
    }

    if (flags & VIR_MIGRATE_PARALLEL) {
        if (virTypedParamsGetInt(params, nparams,
                                VIR_MIGRATE_PARAM_PARALLEL_CONNECTIONS,
                                &parallel_connections) < 0) {
            DBG("Could not get param: VIR_MIGRATE_PARAM_PARALLEL_CONNECTIONS");
        } else {
            DBG("VIR_MIGRATE_PARAM_PARALLEL_CONNECTIONS: %d", parallel_connections);
        }
    }

    if (parallel_connections < 1) {
        DBG("Unexpected value of parallel_connections: %d. Setting value to 1.", parallel_connections);
        parallel_connections = 1;
    }

    use_tls = flags & VIR_MIGRATE_TLS;

    DBG("chDomainMigratePerform3Params dconnuri: %s dname: %s parallel connection: %d", dconnuri, dname, parallel_connections);

    rc = chDomainMigratePerform3Impl(vm,
                                     driver,
                                     xmlin,
                                     dconnuri,
                                     uri,
                                     cookiein,
                                     cookieinlen,
                                     cookieout,
                                     cookieoutlen,
                                     flags,
                                     dname,
                                     parallel_connections,
                                     use_tls);
error:
    virDomainObjEndAPI(&vm);
    return rc;
}

/**
 * Adopts the state that CH reports for a received VM. CH keeps a VM paused
 * if it was paused on the source. Like QEMU, report it as paused by the
 * user.
 *
 * A VMM that cannot report its state is broken. Still keep the guest and
 * assume the common case, that CH resumed the VM: the source VMM is gone
 * already, so this is the only copy of the guest.
 */
static void
chMigrationDstUpdateState(virDomainObj *vm,
                          virObjectEvent **event)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autoptr(virJSONValue) info = NULL;
    const char *state = NULL;

    if (!priv->monitor || virCHMonitorGetInfo(priv->monitor, &info) < 0) {
        VIR_ERROR(_("VMM of domain '%1$s' did not report its state after the incoming migration, assuming it runs: %2$s"),
                  vm->def->name, virGetLastErrorMessage());
        virResetLastError();
    } else {
        state = virJSONValueObjectGetString(info, "state");
    }

    if (STREQ_NULLABLE(state, "Paused")) {
        // No vm:resumed follows.
        priv->runningReason = VIR_DOMAIN_RUNNING_UNKNOWN;
        virDomainObjSetState(vm, VIR_DOMAIN_PAUSED, VIR_DOMAIN_PAUSED_USER);
        *event = virDomainEventLifecycleNewFromObj(vm,
                                                   VIR_DOMAIN_EVENT_SUSPENDED,
                                                   VIR_DOMAIN_EVENT_SUSPENDED_PAUSED);
    } else {
        virDomainObjSetState(vm, VIR_DOMAIN_RUNNING,
                             VIR_DOMAIN_RUNNING_MIGRATED);
    }
}

/**
 * Records a successful incoming migration: the guest already runs on this
 * host. Returns the domain even if persisting it fails, as the source VMM
 * is gone and cannot resume the guest.
 */
static virDomainPtr
chMigrationDstFinishSuccess(virConnectPtr dconn,
                            virCHDriver *driver,
                            virDomainObj *vm,
                            unsigned long flags,
                            virObjectEvent **event)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    virDomainPtr dom = NULL;
    virDomainDef *vmdef = NULL;
    virDomainDef *persistentDefToRepair = NULL;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);

    if (!(dom = virGetDomain(dconn, vm->def->name, vm->def->uuid, vm->def->id)))
        DBG("virGetDomain failed.");

    chMigrationDstUpdateState(vm, event);

    if (priv->monitor && virCHProcessUpdateInfo(vm) < 0) {
        DBG("Could not update console info. Consider that non-fatal.");
    }

    if (flags & VIR_MIGRATE_PERSIST_DEST) {
        bool newPersistentDef = !vm->newDef;

        vm->persistent = 1;
        if (!(vmdef = virDomainObjGetPersistentDef(driver->xmlopt, vm, NULL)))
            return dom;
        if (newPersistentDef)
            persistentDefToRepair = vmdef;
    }

    /* CH restores disk IDs from its migration stream, independently of
     * the destination XML. Always reconcile before saving either
     * definition: old sources omit disk cookies, and even new cookies
     * can contain aliases from an already corrupted source.
     * The guest has already moved: a repair failure must not roll back
     * the migration or terminate the running destination VM. */
    if (chDomainReconcileDiskAliases(vm, persistentDefToRepair) < 0) {
        VIR_WARN("DISK ALIAS REPAIR FAILED after migration of domain '%s': %s. "
                 "The VM remains running; disk operations require attention!",
                 vm->def->name, virGetLastErrorMessage());
        virResetLastError();
    }

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
        DBG("Failed to save status on vm %s", vm->def->name);
    }

    if (flags & VIR_MIGRATE_PERSIST_DEST) {
        DBG("Persisting domain at destination");
        /* virDomainDefSave() reports the error itself. */
        ignore_value(virDomainDefSave(vmdef, driver->xmlopt, cfg->configDir));
    }

    return dom;
}

/**
 * Cleans up after the receive thread reported a failed incoming migration.
 */
static void
chMigrationDstFinishFailure(virCHDriver *driver,
                            virDomainObj *vm)
{
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);

    virReportError(VIR_ERR_OPERATION_FAILED,
                   _("incoming migration of domain '%1$s' failed"),
                   vm->def->name);

    // Kill the chv process. We have no idea what happened, so better be on the
    // safe side. Only stopping the process, i.e. sending SIGTERM might result
    // unsuccessful network cleanup if the chv process is not plating nice with us.
    if (virCHProcessKill(driver, vm, VIR_DOMAIN_SHUTOFF_DESTROYED) < 0)
        return;

    virDomainObjRemoveTransientDef(vm);

    if (virDomainDeleteConfig(cfg->stateDir, cfg->autostartDir, vm) < 0)
        return;
    if (virDomainDeleteConfig(cfg->configDir, cfg->autostartDir, vm) < 0)
        return;

    virCHDomainRemoveInactive(driver, vm);
}

/**
 * Runs on the destination in p2p mode when the VMM has received the migration
 * (or should have). It updates the internal records of the VM state.
 */
static virDomainPtr
chDomainMigrateFinish3(virConnectPtr dconn,
                       const char *dname,
                       const char *cookiein,
                       int cookieinlen,
                       char **cookieout,
                       int *cookieoutlen,
                       const char *dconnuri G_GNUC_UNUSED,
                       const char *uri G_GNUC_UNUSED,
                       unsigned long flags,
                       int cancelled)
{
    virCHDriver *driver = dconn->privateData;
    virDomainObj *vm = NULL;
    virDomainPtr dom = NULL;
    virCHDomainObjPrivate *priv = NULL;
    virObjectEvent *event = NULL;

    DBG("chDomainMigrateFinish3 %p %s %s %d %p %p %lu %d",
        dconn, dname, cookiein, cookieinlen, cookieout, cookieoutlen, flags, cancelled);

    vm = virDomainObjListFindByName(driver->domains, dname);
    if (!vm) {
        virReportError(VIR_ERR_NO_DOMAIN,
                       _("no domain with matching name '%1$s'"), dname);
        return NULL;
    }
    DBG("Domain %s has been found", dname);

    if (virDomainMigrateFinish3EnsureACL(dconn, vm->def) < 0) {
        virDomainObjEndAPI(&vm);
        return NULL;
    }

    /* The ch P2P source, chDomainMigratePerform3Impl(), only calls finish
     * after a successful migration. */
    if (cancelled != 0) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                       _("cancelling an incoming migration is not supported"));
        virDomainObjEndAPI(&vm);
        return NULL;
    }

    priv = vm->privateData;

    virThreadJoin(priv->migrationDstReceiveThr);
    VIR_FREE(priv->migrationDstReceiveThr);

    // If priv->args->success is false, our migrationDstReceiveThr indicated an error.
    if (priv->args->success)
        dom = chMigrationDstFinishSuccess(dconn, driver, vm, flags, &event);
    else
        chMigrationDstFinishFailure(driver, vm);

    virCHDomainMigrationDstFreeArgs(priv);
    virDomainObjEndAsyncJob(vm);
    virDomainObjEndAPI(&vm);
    virObjectEventStateQueue(driver->domainEventState, event);
    return dom;
}

static virDomainPtr
chDomainMigrateFinish3Params(virConnectPtr dconn,
                               virTypedParameterPtr params,
                               int nparams,
                               const char *cookiein,
                               int cookieinlen,
                               char **cookieout,
                               int *cookieoutlen,
                               unsigned int flags,
                               int cancelled)
{
    const char *dname = NULL;
    if (virTypedParamsGetString(params, nparams,
                                VIR_MIGRATE_PARAM_DEST_NAME,
                                &dname) < 0)
        return NULL;
    return chDomainMigrateFinish3(dconn, dname, cookiein, cookieinlen, cookieout, cookieoutlen, NULL, NULL, flags, cancelled);
}

static int
chDomainAttachDeviceLive(virDomainObj *vm,
                         virDomainDeviceDef *dev,
                         virCHDriver *driver)
{
    int ret = -1;
    virCHDomainObjPrivate *priv = vm->privateData;
    virCHMonitor *mon = priv->monitor;
    virJSONValue *response = NULL;

    switch (dev->type) {
    case VIR_DOMAIN_DEVICE_DISK: {
        g_autoptr(virJSONValue) disks = NULL;
        g_autofree char *payload = NULL;
        g_autofree char *idTmp = NULL;

        if (chAssignDeviceDiskAlias(vm->def, dev->data.disk) < 0) {
            DBG("assigning disk alias failed");
            break;
        }

        if (chEnsurePciAddress(vm, dev)) {
            virReportError(VIR_ERR_INTERNAL_ERROR,
                _("Couldn't allocate PCI device slot for device %s!"), dev->data.disk->info.alias);
            return -1;
        }

        disks = virJSONValueNewArray();
        if (virCHMonitorBuildDiskJson(disks, dev->data.disk) < 0) {
            DBG("Attach disk failed");
            chDomainReleaseDeviceAddress(vm, &dev->data.disk->info);
            break;
        }
        payload = virJSONValueToString(virJSONValueArrayGet(disks, 0), false);

        VIR_DEBUG("Attach disk %s", payload);

        response = virCHMonitorPut(priv->monitor, URL_VM_ADD_DISK, payload);

        if (!response) {
            DBG("Attach disk failed. Invalid CH response.");
            chDomainReleaseDeviceAddress(vm, &dev->data.disk->info);
            break;
        }

        DBG("Disk : dst: %s drivername: %s alias: %s PCI slot: %d", dev->data.disk->dst, dev->data.disk->driverName, dev->data.disk->info.alias, dev->data.disk->info.addr.pci.slot);
        virDomainDiskInsert(vm->def, dev->data.disk);
        dev->data.disk = NULL;
        ret = 0;
        break;
    }
    case VIR_DOMAIN_DEVICE_NET:
    {
        if (chEnsurePciAddress(vm, dev)) {
            virReportError(VIR_ERR_INTERNAL_ERROR,
                ("Couldn't allocate PCI device slot for Net device: %s!"), dev->data.net->info.alias);
            return -1;
        }
        virDomainNetInsert(vm->def, dev->data.net);
        ret = chProcessAddNetworkDevice(driver, mon, vm->def, dev->data.net);
        dev->data.net = NULL;
        break;
    }
    case VIR_DOMAIN_DEVICE_LEASE:
    case VIR_DOMAIN_DEVICE_FS:
    case VIR_DOMAIN_DEVICE_INPUT:
    case VIR_DOMAIN_DEVICE_HOSTDEV:
    case VIR_DOMAIN_DEVICE_WATCHDOG:
    case VIR_DOMAIN_DEVICE_CONTROLLER:
    case VIR_DOMAIN_DEVICE_REDIRDEV:
    case VIR_DOMAIN_DEVICE_CHR:
    case VIR_DOMAIN_DEVICE_RNG:
    case VIR_DOMAIN_DEVICE_SHMEM:
    case VIR_DOMAIN_DEVICE_MEMORY:
    case VIR_DOMAIN_DEVICE_VSOCK:
    case VIR_DOMAIN_DEVICE_NONE:
    case VIR_DOMAIN_DEVICE_SOUND:
    case VIR_DOMAIN_DEVICE_VIDEO:
    case VIR_DOMAIN_DEVICE_GRAPHICS:
    case VIR_DOMAIN_DEVICE_HUB:
    case VIR_DOMAIN_DEVICE_SMARTCARD:
    case VIR_DOMAIN_DEVICE_MEMBALLOON:
    case VIR_DOMAIN_DEVICE_NVRAM:
    case VIR_DOMAIN_DEVICE_TPM:
    case VIR_DOMAIN_DEVICE_PANIC:
    case VIR_DOMAIN_DEVICE_IOMMU:
    case VIR_DOMAIN_DEVICE_AUDIO:
    case VIR_DOMAIN_DEVICE_CRYPTO:
    case VIR_DOMAIN_DEVICE_PSTORE:
    case VIR_DOMAIN_DEVICE_LAST:
    default:
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                       _("live attach of device '%1$s' is not supported"),
                       virDomainDeviceTypeToString(dev->type));
        break;
    }

    virJSONValueFree(response);
    return ret;
}

static int
chDomainAttachDeviceConfig(virDomainDef *vmdef,
                           virDomainDeviceDef *dev,
                           unsigned int parse_flags,
                           virDomainXMLOption *xmlopt)
{
    virDomainDiskDef *disk;

    switch (dev->type) {
    case VIR_DOMAIN_DEVICE_DISK:
        disk = dev->data.disk;
        if (virDomainDiskIndexByName(vmdef, disk->dst, true) >= 0) {
            virReportError(VIR_ERR_OPERATION_INVALID,
                           _("target %1$s already exists"), disk->dst);
            return -1;
        }
        if (virDomainDiskTranslateSourcePool(disk) < 0) {
            DBG("virDomainDiskTranslateSourcePool failed");
            return -1;
        }

        virDomainDiskInsert(vmdef, disk);
        /* vmdef has the pointer. Generic codes for vmdef will do all jobs */
        dev->data.disk = NULL;
        break;
    case VIR_DOMAIN_DEVICE_NET:
    {
        /*
         * Calling g_steal_pointer here has the same effect as setting the
         * pointer to null like in the disk case. Not doing so leads to errors
         * in some cases e.g. hotplugging a persistant device and shutting down
         * and starting the domain.
         */
        virDomainNetInsert(vmdef, g_steal_pointer(&dev->data.net));
        break;
    }
    case VIR_DOMAIN_DEVICE_SOUND:
    case VIR_DOMAIN_DEVICE_HOSTDEV:
    case VIR_DOMAIN_DEVICE_LEASE:
    case VIR_DOMAIN_DEVICE_CONTROLLER:
    case VIR_DOMAIN_DEVICE_CHR:
    case VIR_DOMAIN_DEVICE_FS:
    case VIR_DOMAIN_DEVICE_RNG:
    case VIR_DOMAIN_DEVICE_MEMORY:
    case VIR_DOMAIN_DEVICE_REDIRDEV:
    case VIR_DOMAIN_DEVICE_SHMEM:
    case VIR_DOMAIN_DEVICE_WATCHDOG:
    case VIR_DOMAIN_DEVICE_INPUT:
    case VIR_DOMAIN_DEVICE_VSOCK:
    case VIR_DOMAIN_DEVICE_IOMMU:
    case VIR_DOMAIN_DEVICE_VIDEO:
    case VIR_DOMAIN_DEVICE_GRAPHICS:
    case VIR_DOMAIN_DEVICE_HUB:
    case VIR_DOMAIN_DEVICE_SMARTCARD:
    case VIR_DOMAIN_DEVICE_MEMBALLOON:
    case VIR_DOMAIN_DEVICE_NVRAM:
    case VIR_DOMAIN_DEVICE_NONE:
    case VIR_DOMAIN_DEVICE_TPM:
    case VIR_DOMAIN_DEVICE_PANIC:
    case VIR_DOMAIN_DEVICE_AUDIO:
    case VIR_DOMAIN_DEVICE_CRYPTO:
    case VIR_DOMAIN_DEVICE_PSTORE:
    case VIR_DOMAIN_DEVICE_LAST:
         virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                        _("persistent attach of device '%1$s' is not supported"),
                        virDomainDeviceTypeToString(dev->type));
         return -1;
    }
    if (virDomainDefPostParse(vmdef, parse_flags, xmlopt, NULL) < 0) {
        DBG("virDomainDefPostParse failed");
        return -1;
    }

    if (virDomainDefValidate(vmdef, parse_flags, xmlopt, NULL) < 0) {
        DBG("virDomainDefValidate failed");
        return -1;
    }

    return 0;
}

static void
chDomainAttachDeviceLiveAndConfigHomogenize(const virDomainDeviceDef *devConf,
                                              virDomainDeviceDef *devLive)
{
    /*
     * Fixup anything that needs to be identical in the live and
     * config versions of DeviceDef, but might not be. Do this by
     * changing the contents of devLive. This is done after all
     * post-parse tweaks and validation, so be very careful about what
     * changes are made. (For example, it would be a very bad idea to
     * change assigned PCI, scsi, or sata addresses, as it could lead
     * to a conflict and there would be nothing to catch it except
     * qemu itself!)
     */

    /* MAC address should be identical in both DeviceDefs, but if it
     * wasn't specified in the XML, and was instead autogenerated, it
     * will be different for the two since they are each the result of
     * a separate parser call. If it *was* specified, it will already
     * be the same, so copying does no harm.
     */

    if (devConf->type == VIR_DOMAIN_DEVICE_NET)
        virMacAddrSet(&devLive->data.net->mac, &devConf->data.net->mac);

}

/* Syncs the addresses of a given disk between two domain definitions.
 *
 * Finds the disk in both, `dest` and `source` and copies the address
 * member of the disk in `source` to `dest`.
 *
 * @dest: Domain definition that contains the destination disk
 * @source: Domain definition that contains the source disk
 * @disk: Disk definition used to identify the disk in `source` and `destination`
 *
 * 0 indicates success, -1 failure
 */
static int chSyncDiskAddressesBetweenConfigs(virDomainDef *dest, virDomainDef *source, virDomainDiskDef* disk) {
    virDomainDiskDef* disk_def_live = NULL;
    virDomainDiskDef* disk_def_pers = NULL;
    if (!(disk_def_live = virDomainDiskByName(source, disk->dst, true))) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                        _("target %1$s does not exists in live configuration"), disk->dst);
        return -1;
    }
    if (!(disk_def_pers = virDomainDiskByName(dest, disk->dst, true))) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                        _("target %1$s does not exists in persistent configuration"), disk->dst);
        return -1;
    }
    if (disk_def_live->info.type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
        disk_def_pers->info.type = disk_def_live->info.type;
        disk_def_pers->info.addr = disk_def_live->info.addr;
    }
    return 0;
}

/* Syncs the addresses of a given network device between two domain definitions.
 *
 * Finds the network device in both, `dest` and `source` and copies the address
 * member of the network definition in `source` to `dest`.
 *
 * @dest: Domain definition that contains the destination network device definition
 * @source: Domain definition that contains the source network device definition
 * @disk: Network device definition used to identify the disk in `source` and `destination`
 *
 * 0 indicates success, -1 failure
 */
static int chSyncNetAddressesBetweenConfigs(virDomainDef *dest, virDomainDef *source, virDomainNetDef* net) {
    virDomainNetDef* dev_live = NULL;
    virDomainNetDef* dev_pers = NULL;
    if (!(dev_live = virDomainNetFindByName(source, net->ifname))) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                        _("target %1$s does not exists in live configuration"), net->ifname);
        return -1;
    }
    if (!(dev_pers = virDomainNetFindByName(dest, net->ifname))) {
        virReportError(VIR_ERR_OPERATION_INVALID,
                        _("target %1$s does not exists in persistent configuration"), net->ifname);
        return -1;
    }
    if (dev_live->info.type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
        dev_pers->info.type = dev_live->info.type;
        dev_pers->info.addr = dev_live->info.addr;
    }
    return 0;
}

/* Syncs the addresses of a given device between two domain definitions.
 *
 * Finds the device in both, `dest` and `source` and copies the address
 * member of the device definition found in `source` to that found in  `dest`.
 *
 * @dest: Domain definition that contains the destination device definition
 * @source: Domain definition that contains the source device definition
 * @dev: Device definition used to identify the device in `source` and `destination`
 *
 * 0 indicates success, -1 failure
 */
static int chSyncDeviceAddressLiveAndPersistent(virDomainDef *dest, virDomainDef *source, virDomainDeviceDef* dev) {
    switch (dev->type) {
    case VIR_DOMAIN_DEVICE_DISK:
        return chSyncDiskAddressesBetweenConfigs(dest, source, dev->data.disk);
        break;
    case VIR_DOMAIN_DEVICE_NET:
        return chSyncNetAddressesBetweenConfigs(dest, source, dev->data.net);
        break;
    case VIR_DOMAIN_DEVICE_SOUND:
    case VIR_DOMAIN_DEVICE_HOSTDEV:
    case VIR_DOMAIN_DEVICE_LEASE:
    case VIR_DOMAIN_DEVICE_CONTROLLER:
    case VIR_DOMAIN_DEVICE_CHR:
    case VIR_DOMAIN_DEVICE_FS:
    case VIR_DOMAIN_DEVICE_RNG:
    case VIR_DOMAIN_DEVICE_MEMORY:
    case VIR_DOMAIN_DEVICE_REDIRDEV:
    case VIR_DOMAIN_DEVICE_SHMEM:
    case VIR_DOMAIN_DEVICE_WATCHDOG:
    case VIR_DOMAIN_DEVICE_INPUT:
    case VIR_DOMAIN_DEVICE_VSOCK:
    case VIR_DOMAIN_DEVICE_IOMMU:
    case VIR_DOMAIN_DEVICE_VIDEO:
    case VIR_DOMAIN_DEVICE_GRAPHICS:
    case VIR_DOMAIN_DEVICE_HUB:
    case VIR_DOMAIN_DEVICE_SMARTCARD:
    case VIR_DOMAIN_DEVICE_MEMBALLOON:
    case VIR_DOMAIN_DEVICE_NVRAM:
    case VIR_DOMAIN_DEVICE_NONE:
    case VIR_DOMAIN_DEVICE_TPM:
    case VIR_DOMAIN_DEVICE_PANIC:
    case VIR_DOMAIN_DEVICE_AUDIO:
    case VIR_DOMAIN_DEVICE_CRYPTO:
    case VIR_DOMAIN_DEVICE_PSTORE:
    case VIR_DOMAIN_DEVICE_LAST:
         DBG("Device does not need to sync addresses");
    }
    return 0;
}

static int
chDomainAttachDeviceLiveAndConfig(virDomainObj *vm,
                                  virCHDriver *driver,
                                  const char *xml,
                                  unsigned int flags)
{
    // virCHDomainObjPrivate *priv = vm->privateData;
    unsigned int parse_flags = VIR_DOMAIN_DEF_PARSE_INACTIVE |
                               VIR_DOMAIN_DEF_PARSE_ABI_UPDATE;
    virObjectEvent *event = NULL;
    g_autoptr(virDomainDeviceDef) devLive = NULL;
    g_autoptr(virDomainDef) vmdef = NULL;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    g_autoptr(virDomainDeviceDef) devConf = NULL;
    virDomainDeviceDef devConfSave = { 0 };

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    cfg = virCHDriverGetConfig(driver);

    if (flags & VIR_DOMAIN_AFFECT_CONFIG) {
        vmdef = virDomainObjCopyPersistentDef(vm, driver->xmlopt,
                                              NULL/*priv->qemuCaps*/);
        if (!vmdef)
            return -1;

        if (!(devConf = virDomainDeviceDefParse(xml, vmdef,
                                                driver->xmlopt, NULL /*priv->qemuCaps*/,
                                                parse_flags)))
            return -1;
        /*
         * devConf will be NULLed out by
         * qemuDomainAttachDeviceConfig(), so save it for later use by
         * qemuDomainAttachDeviceLiveAndConfigHomogenize()
         */
        devConfSave = *devConf;

        if (virDomainDeviceValidateAliasForHotplug(vm, devConf,
                                                   VIR_DOMAIN_AFFECT_CONFIG) < 0)
            return -1;

        if (virDomainDefCompatibleDevice(vmdef, devConf, NULL,
                                         VIR_DOMAIN_DEVICE_ACTION_ATTACH,
                                         false) < 0)
            return -1;

        if (chDomainAttachDeviceConfig(vmdef, devConf,
                                         parse_flags,
                                         driver->xmlopt) < 0)
            return -1;
    }

    if (flags & VIR_DOMAIN_AFFECT_LIVE) {
        if (!(devLive = virDomainDeviceDefParse(xml, vm->def,
                                                driver->xmlopt, NULL/*priv->qemuCaps*/,
                                                parse_flags))) {
            return -1;
        }

        if (flags & VIR_DOMAIN_AFFECT_CONFIG)
            chDomainAttachDeviceLiveAndConfigHomogenize(&devConfSave, devLive);

        if (virDomainDeviceValidateAliasForHotplug(vm, devLive,
                                                VIR_DOMAIN_AFFECT_LIVE) < 0)
            return -1;

        if (virDomainDefCompatibleDevice(vm->def, devLive, NULL,
                                        VIR_DOMAIN_DEVICE_ACTION_ATTACH,
                                        true) < 0) {
            return -1;
        }
        // Store the device definition for later syncing. Below we assign an address to the device, then attach it and
        // finally clear the pointer.
        devConfSave = *devLive;
        if (chDomainAttachDeviceLive(vm, devLive, driver) < 0) {
            return -1;
        }
        // If we add the device to both, the runtime and persistent config, we need to ensure that we persist the
        // device address. Else we might see the device pop up on another address after restarting the domain.
        if (flags & VIR_DOMAIN_AFFECT_CONFIG) {
            chSyncDeviceAddressLiveAndPersistent(vmdef, vm->def, &devConfSave);
        }

        if (virDomainObjIsActive(vm)) {
            if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
                DBG("Failed to save status on vm %s", vm->def->name);
            }
        }
    }

    if (flags & VIR_DOMAIN_AFFECT_CONFIG) {
        if (virDomainDefSave(vmdef, driver->xmlopt, cfg->configDir) < 0) {
            DBG("virDomainDefSave failed");
            return -1;
        }
        virDomainObjAssignDef(vm, &vmdef, false, NULL);
        /* Event sending if persistent config has changed */
        event = virDomainEventLifecycleNewFromObj(vm,
                                                  VIR_DOMAIN_EVENT_DEFINED,
                                                  VIR_DOMAIN_EVENT_DEFINED_UPDATED);
        virObjectEventStateQueue(driver->domainEventState, event);
    }

    return 0;
}

static int
chDomainAttachDeviceFlags(virDomainPtr dom,
                          const char *xml,
                          unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm = NULL;
    int ret = -1;

    DBG("chDomainAttachDeviceFlags \n%s\n", xml);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainAttachDeviceFlagsEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjUpdateModificationImpact(vm, &flags) < 0)
        goto endjob;

    if (chDomainAttachDeviceLiveAndConfig(vm, driver, xml, flags) < 0)
        goto endjob;

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chFindNet(virDomainDef *def, const char *dst)
{
    size_t i;

    for (i = 0; i < def->nnets; i++) {
        /* ifname may be unset, e.g. for devices that were never started */
        if (STREQ_NULLABLE(def->nets[i]->ifname, dst))
            return i;
    }

    return -1;
}

static int
chDomainDetachPrepNet(virDomainObj *vm,
                      virDomainNetDef *match,
                      virDomainNetDef **detach)
{
    int idx;

    if (!match->ifname) {
        virReportError(VIR_ERR_DEVICE_MISSING,
                       _("no interface name specified"));
        return -1;
    }
    if ((idx = chFindNet(vm->def, match->ifname)) < 0) {
        virReportError(VIR_ERR_DEVICE_MISSING,
                       _("net %1$s not found"), match->ifname);
        return -1;
    }
    *detach = vm->def->nets[idx];

    return 0;
}

static int
chFindDisk(virDomainDef *def, const char *dst)
{
    size_t i;

    for (i = 0; i < def->ndisks; i++) {
        if (STREQ(def->disks[i]->dst, dst))
            return i;
    }

    return -1;
}

static int
chDomainDetachPrepDisk(virDomainObj *vm,
                       virDomainDiskDef *match,
                       virDomainDiskDef **detach)
{
    virDomainDiskDef *disk;
    int idx;

    if ((idx = chFindDisk(vm->def, match->dst)) < 0) {
        virReportError(VIR_ERR_DEVICE_MISSING,
                       _("disk %1$s not found"), match->dst);
        return -1;
    }
    *detach = disk = vm->def->disks[idx];

    return 0;
}


/*
 * Detaches the devices from the running domain and might release the address
 * occupied by it.
 *
 * @vm: Pointer to the VM domain object from which the device is to be removed
 * @match: Device configuration to search in the VM for removal
 * @driver: Unused
 * @async: Unused
 * @free_addr: Instruction the function to either free the address (if true)
 * or keep it allocated (if false).
 */
static int
chDomainDetachDeviceLive(virDomainObj *vm,
                         virDomainDeviceDef *match,
                         virCHDriver */*driver*/,
                         bool /*async*/,
                         bool free_addr )
{
    virDomainDeviceDef detach = { .type = match->type };
    virDomainDeviceInfo *info = NULL;
    virCHDomainObjPrivate *priv = vm->privateData;
    int idx = 0;
    // int ret = -1;
    // int rc;

    if (match->type != VIR_DOMAIN_DEVICE_DISK && match->type != VIR_DOMAIN_DEVICE_NET) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                       _("live detach of device '%1$s' is not supported"),
                       virDomainDeviceTypeToString(match->type));
        return -1;
    }

    if (match->type == VIR_DOMAIN_DEVICE_DISK) {
        if (chDomainDetachPrepDisk(vm, match->data.disk,
                                &detach.data.disk) < 0) {
            DBG("chDomainDetachPrepDisk failed");
            return -1;
        }

        if (chDomainDiskBlockJobIsActive(detach.data.disk)) {
            virReportError(VIR_ERR_BLOCK_COPY_ACTIVE,
                           _("disk '%1$s' already has an active block copy job"),
                           detach.data.disk->dst);
            return -1;
        }
    } else if (match->type == VIR_DOMAIN_DEVICE_NET) {
        if (chDomainDetachPrepNet(vm, match->data.net,
                                 &detach.data.net) < 0) {
            DBG("chDomainDetachPrepNet failed");
            return -1;
        }

    }


    /* "detach" now points to the actual device we want to detach */

    if (!(info = virDomainDeviceGetInfo(&detach))) {
        /*
         * This should never happen, since all of the device types in
         * the switch cases that end with a "break" instead of a
         * return have a virDeviceInfo in them.
         */
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("device of type '%1$s' has no device info"),
                       virDomainDeviceTypeToString(detach.type));
        return -1;
    }


    /* Make generic validation checks common to all device types */

    if (!info->alias) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("Cannot detach %1$s device with no alias"),
                       virDomainDeviceTypeToString(detach.type));
        return -1;
    }

    /**
     * TODO:
     * There can be multiple disks attached to a virtio slot e.g. vda or vdb
     * All of those disks should be removed in the XML and in CHV when detach is called.
     */

    DBG("Try to remove device with id %s", info->alias);
    if (virCHMonitorRemoveDevice(priv->monitor, info->alias) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR, "%s",
                       _("CH API call for device removal failed."));
        return -1;
    }

    // Check if we have to release the address used by the device
    if (free_addr) {
        // Free PCI device addresses
        if (info->type == VIR_DOMAIN_DEVICE_ADDRESS_TYPE_PCI) {
            chDomainReleaseDeviceAddress(vm, info);
        }
    }

    if (match->type == VIR_DOMAIN_DEVICE_DISK) {
        idx = chFindDisk(vm->def, match->data.disk->dst);
        if (idx >= 0) {
            DBG("Remove device from libvirt xml state %d", idx);
            virDomainDiskRemove(vm->def, idx);
            g_clear_pointer(&detach.data.disk, virDomainDiskDefFree);
        }
    } else if (match->type == VIR_DOMAIN_DEVICE_NET) {
        virDomainInterfaceStopDevice(detach.data.net);
        virDomainInterfaceDeleteDevice(vm->def, detach.data.net, false, NULL);
        if ((idx = virDomainNetFindIdx(vm->def, detach.data.net)) < 0)
            return -1;

        virDomainNetRemove(vm->def, idx);
        g_clear_pointer(&detach.data.net, virDomainNetDefFree);
    }

//  cleanup:

    return 0;
}

static int
chDomainDetachDeviceConfig(virDomainDef *vmdef,
                             virDomainDeviceDef *dev,
                             virBitmap * /*chCaps*/,
                             // virQEMUCaps *qemuCaps,
                             unsigned int parse_flags,
                             virDomainXMLOption *xmlopt)
{
    virDomainDiskDef *disk;
    virDomainDiskDef *det_disk;
    virDomainNetDef *net;
    /*virDomainSoundDef *sound;
    virDomainHostdevDef *hostdev;
    virDomainHostdevDef *det_hostdev;
    virDomainLeaseDef *lease;
    virDomainLeaseDef *det_lease;
    virDomainControllerDef *cont;
    virDomainControllerDef *det_cont;
    virDomainChrDef *chr;
    virDomainFSDef *fs;
    virDomainMemoryDef *mem;*/
    int idx;

    switch (dev->type) {
    case VIR_DOMAIN_DEVICE_DISK:
        disk = dev->data.disk;
        if (!(det_disk = virDomainDiskRemoveByName(vmdef, disk->dst))) {
            virReportError(VIR_ERR_DEVICE_MISSING,
                           _("no target device %1$s"), disk->dst);
            return -1;
        }
        virDomainDiskDefFree(det_disk);
        break;

    case VIR_DOMAIN_DEVICE_NET:
        net = dev->data.net;
        if ((idx = virDomainNetFindIdx(vmdef, net)) < 0)
            return -1;

        /* this is guaranteed to succeed */
        virDomainNetDefFree(virDomainNetRemove(vmdef, idx));
        break;

    case VIR_DOMAIN_DEVICE_SOUND:
    case VIR_DOMAIN_DEVICE_HOSTDEV:
    case VIR_DOMAIN_DEVICE_LEASE:
    case VIR_DOMAIN_DEVICE_CONTROLLER:
    case VIR_DOMAIN_DEVICE_CHR:
    case VIR_DOMAIN_DEVICE_FS:
    case VIR_DOMAIN_DEVICE_RNG:
    case VIR_DOMAIN_DEVICE_MEMORY:
    case VIR_DOMAIN_DEVICE_REDIRDEV:
    case VIR_DOMAIN_DEVICE_SHMEM:
    case VIR_DOMAIN_DEVICE_WATCHDOG:
    case VIR_DOMAIN_DEVICE_INPUT:
    case VIR_DOMAIN_DEVICE_VSOCK:
    case VIR_DOMAIN_DEVICE_IOMMU:
    case VIR_DOMAIN_DEVICE_VIDEO:
    case VIR_DOMAIN_DEVICE_GRAPHICS:
    case VIR_DOMAIN_DEVICE_HUB:
    case VIR_DOMAIN_DEVICE_SMARTCARD:
    case VIR_DOMAIN_DEVICE_MEMBALLOON:
    case VIR_DOMAIN_DEVICE_NVRAM:
    case VIR_DOMAIN_DEVICE_NONE:
    case VIR_DOMAIN_DEVICE_TPM:
    case VIR_DOMAIN_DEVICE_PANIC:
    case VIR_DOMAIN_DEVICE_AUDIO:
    case VIR_DOMAIN_DEVICE_CRYPTO:
    case VIR_DOMAIN_DEVICE_PSTORE:
    case VIR_DOMAIN_DEVICE_LAST:
         virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                        _("persistent deattach of device '%1$s' is not supported"),
                        virDomainDeviceTypeToString(dev->type));
         return -1;
    }
    if (virDomainDefPostParse(vmdef, parse_flags, xmlopt, NULL) < 0) {
        DBG("virDomainDefPostParse failed");
        return -1;
    }

    if (virDomainDefValidate(vmdef, parse_flags, xmlopt, NULL) < 0) {
        DBG("virDomainDefValidate failed");
        return -1;
    }

    return 0;
}

static bool chDomainContainsDevice(virDomainDef* dom_def, virDomainDeviceDef* dev_def) {
    switch (dev_def->type) {
        case VIR_DOMAIN_DEVICE_DISK:
            return NULL != virDomainDiskByName(dom_def, dev_def->data.disk->dst, false);
            break;
        case VIR_DOMAIN_DEVICE_NET:
            return NULL != virDomainNetFindByName(dom_def, dev_def->data.net->ifname);
            break;
            case VIR_DOMAIN_DEVICE_SOUND:
        case VIR_DOMAIN_DEVICE_HOSTDEV:
        case VIR_DOMAIN_DEVICE_LEASE:
        case VIR_DOMAIN_DEVICE_CONTROLLER:
        case VIR_DOMAIN_DEVICE_CHR:
        case VIR_DOMAIN_DEVICE_FS:
        case VIR_DOMAIN_DEVICE_RNG:
        case VIR_DOMAIN_DEVICE_MEMORY:
        case VIR_DOMAIN_DEVICE_REDIRDEV:
        case VIR_DOMAIN_DEVICE_SHMEM:
        case VIR_DOMAIN_DEVICE_WATCHDOG:
        case VIR_DOMAIN_DEVICE_INPUT:
        case VIR_DOMAIN_DEVICE_VSOCK:
        case VIR_DOMAIN_DEVICE_IOMMU:
        case VIR_DOMAIN_DEVICE_VIDEO:
        case VIR_DOMAIN_DEVICE_GRAPHICS:
        case VIR_DOMAIN_DEVICE_HUB:
        case VIR_DOMAIN_DEVICE_SMARTCARD:
        case VIR_DOMAIN_DEVICE_MEMBALLOON:
        case VIR_DOMAIN_DEVICE_NVRAM:
        case VIR_DOMAIN_DEVICE_NONE:
        case VIR_DOMAIN_DEVICE_TPM:
        case VIR_DOMAIN_DEVICE_PANIC:
        case VIR_DOMAIN_DEVICE_AUDIO:
        case VIR_DOMAIN_DEVICE_CRYPTO:
        case VIR_DOMAIN_DEVICE_PSTORE:
        case VIR_DOMAIN_DEVICE_LAST:
            virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                           _("Currently no support for check existence for devices of type `%s`"),
                           virDomainDeviceTypeToString(dev_def->type));
    }
    return false;
}

static int
chDomainDetachDeviceLiveAndConfig(virCHDriver *driver,
                                  virDomainObj *vm,
                                  const char *xml,
                                  unsigned int flags)
{
    virObjectEvent *event = NULL;
    g_autoptr(virCHDriverConfig) cfg = NULL;
    g_autoptr(virDomainDeviceDef) dev_config = NULL;
    g_autoptr(virDomainDeviceDef) dev_live = NULL;
    unsigned int parse_flags = VIR_DOMAIN_DEF_PARSE_SKIP_VALIDATE;
    g_autoptr(virDomainDef) vmdef = NULL;

    virCheckFlags(VIR_DOMAIN_AFFECT_LIVE |
                  VIR_DOMAIN_AFFECT_CONFIG, -1);

    DBG("chDomainDetachDeviceLiveAndConfig\nxml: %s", xml);

    cfg = virCHDriverGetConfig(driver);

    if ((flags & VIR_DOMAIN_AFFECT_CONFIG) &&
        !(flags & VIR_DOMAIN_AFFECT_LIVE))
        parse_flags |= VIR_DOMAIN_DEF_PARSE_INACTIVE;

    // Get config from both, live and config. We need `dev_config` in any case to
    // decide if we should keep the address allocated in the live domain.
    vmdef = virDomainObjCopyPersistentDef(vm, driver->xmlopt, NULL);
    /* Make a copy for updated domain. */
    dev_config = virDomainDeviceDefParse(xml, vmdef, driver->xmlopt, NULL, parse_flags);
    dev_live = virDomainDeviceDefParse(xml, vm->def, driver->xmlopt,NULL, parse_flags);

    if (flags & VIR_DOMAIN_AFFECT_CONFIG) {
        if (dev_config &&
            dev_config->type == VIR_DOMAIN_DEVICE_DISK) {
            virDomainDiskDef *disk = virDomainDiskByName(vm->def,
                                                         dev_config->data.disk->dst,
                                                         false);

            if (disk && chDomainDiskBlockJobIsActive(disk)) {
                virReportError(VIR_ERR_BLOCK_COPY_ACTIVE,
                               _("disk '%1$s' already has an active block copy job"),
                               disk->dst);
                return -1;
            }
        }

         if (!vmdef)
             return -1;

        if (!dev_config) {
            VIR_ERROR("%s:%d: Tried to detach non-present device from config!",
                      __FILE_NAME__,
                      __LINE__);
        }


         if (chDomainDetachDeviceConfig(vmdef, dev_config, NULL,
                                          parse_flags,
                                          driver->xmlopt) < 0)
             return -1;
    }

    if (flags & VIR_DOMAIN_AFFECT_LIVE) {
        bool free_addr = false;
        int rc;

        // Only release the address, if the device is not present in the persistent config
        // or if it is removed from both, the live and persistent config.
        if (!chDomainContainsDevice(vmdef, dev_live) || (flags & VIR_DOMAIN_AFFECT_CONFIG))
            free_addr = true;

        if (!dev_live) {
            VIR_ERROR("%s:%d: Tried to detach non-present device from live!",
                      __FILE_NAME__,
                      __LINE__);
        }

        if ((rc = chDomainDetachDeviceLive(vm, dev_live, driver, false, free_addr)) < 0)
            return -1;

        if (virDomainObjIsActive(vm)) {
            if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0) {
                DBG("Failed to save status on vm %s", vm->def->name);
            }
        }
    }

    /* Finally, if no error until here, we can save config. */
    if (flags & VIR_DOMAIN_AFFECT_CONFIG) {
        if (virDomainDefSave(vmdef, driver->xmlopt, cfg->configDir) < 0)
            return -1;

        virDomainObjAssignDef(vm, &vmdef, false, NULL);

        /* Event sending if persistent config has changed */
        event = virDomainEventLifecycleNewFromObj(vm,
                                                  VIR_DOMAIN_EVENT_DEFINED,
                                                  VIR_DOMAIN_EVENT_DEFINED_UPDATED);
        virObjectEventStateQueue(driver->domainEventState, event);
    }

    return 0;
}

static int
chDomainAttachDevice(virDomainPtr dom,
                     const char *xml)
{
    return chDomainAttachDeviceFlags(dom, xml, VIR_DOMAIN_AFFECT_LIVE);
}

static int
chDomainDetachDeviceFlags(virDomainPtr dom,
                          const char *xml,
                          unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm = NULL;
    int ret = -1;

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    if (virDomainDetachDeviceFlagsEnsureACL(dom->conn, vm->def, flags) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjUpdateModificationImpact(vm, &flags) < 0)
        goto endjob;

    if (chDomainDetachDeviceLiveAndConfig(driver, vm, xml, flags) < 0)
        goto endjob;

    ret = 0;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int chDomainDetachDevice(virDomainPtr dom, const char *xml)
{
    return chDomainDetachDeviceFlags(dom, xml,
                                     VIR_DOMAIN_AFFECT_LIVE);
}

/* static void chNotifyLoadDomain(virDomainObj *vm, int newVM, void *opaque) */
/* { */
    /* virCHDriver *driver = opaque; */

    /* if (newVM) { */
        /* virObjectEvent *event = */
            /* virDomainEventLifecycleNewFromObj(vm, */
                                     /* VIR_DOMAIN_EVENT_DEFINED, */
                                     /* VIR_DOMAIN_EVENT_DEFINED_ADDED); */
        /* virObjectEventStateQueue(driver->domainEventState, event); */
    /* } */
/* } */
static int
chStateReload(void)
{
    /* g_autoptr(virCHDriverConfig) cfg = NULL; */

    DBG("in chStateReload\n");

    /* if (!ch_driver) */
        /* return 0; */

    /* cfg = virCHDriverGetConfig(ch_driver); */
    /* virDomainObjListLoadAllConfigs(ch_driver->domains, */
                                   /* cfg->configDir, */
                                   /* cfg->autostartDir, false, */
                                   /* ch_driver->xmlopt, */
                                   /* chNotifyLoadDomain, ch_driver); */
    return 0;
}

static int
chStateStop(void)
{
    DBG("in chStateStop\n");
    /* g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(qemu_driver); */
    /* virDomainDriverAutoShutdownConfig ascfg = { */
        /* .uri = cfg->uri, */
        /* .trySave = cfg->autoShutdownTrySave, */
        /* .tryShutdown = cfg->autoShutdownTryShutdown, */
        /* .poweroff = cfg->autoShutdownPoweroff, */
        /* .waitShutdownSecs = cfg->autoShutdownWait, */
        /* .saveBypassCache = cfg->autoSaveBypassCache, */
        /* .autoRestore = cfg->autoShutdownRestore, */
    /* }; */

    /* virDomainDriverAutoShutdown(&ascfg); */

    return 0;
}

static int
chDomainObjUnrefMonitor(virDomainObj *vm,
                        void *opaque G_GNUC_UNUSED)
{
    virCHDomainObjPrivate *priv = CH_DOMAIN_PRIVATE(vm);
    VIR_LOCK_GUARD lock = virObjectLockGuard(vm);

    g_clear_pointer(&priv->monitor, virObjectUnref);

    return 0;
}

static int
chStateShutdownPrepare(void)
{
    DBG("Shutdown libvirt daemon\n");
    // We can reach this function before chStateInitialize is completed.
    if (!ch_driver) {
        return 0;
    }

    g_atomic_int_set(&ch_driver->shuttingDown, 1);

    if (ch_driver->workerPool)
        virThreadPoolStop(ch_driver->workerPool);

    return 0;
}

static int
chStateShutdownWait(void)
{
    DBG("chStateShutdownWait\n");
    // We can reach this function before chStateInitialize is completed.
    if (!ch_driver) {
        VIR_WARN("No ch_driver object yet. Early return.");
        return 0;
    }
    if (ch_driver->workerPool)
        virThreadPoolDrain(ch_driver->workerPool);

    virMutexLock(&ch_driver->lock);
    while (ch_driver->eventHandlerThreads > 0)
        ignore_value(virCondWait(&ch_driver->eventHandlerCond,
                                 &ch_driver->lock));
    virMutexUnlock(&ch_driver->lock);

    return 0;
}

/**
 * Retrieve the currently available CPU profiles formatted as
 * virDomainCapsCPUModels.
 *
 * While we currently return all available models here, the function is meant
 * to filter the models and only return actually usable models in the current
 * environment libvirt is running on.
 *
 * This function is meant to be from within the GetDomainCapabilities API call.
 */
static
virDomainCapsCPUModels* getCpuModels(void)
{
    size_t num_models = sizeof(cpu_models) / sizeof(cpu_models[0]);
    virDomainCapsCPUModels *cpuModels = virDomainCapsCPUModelsNew(num_models);
    size_t i = 0;

    for (i = 0; i < num_models; i++) {
        virDomainCapsCPUModelsAdd(cpuModels, cpu_models[i], true, NULL, false, "Intel", cpu_models[i]);
    }

    return cpuModels;
}

/**
 * Return the capabilities of the emulator with respect to host and libvirt.
 *
 * This function is called in the context of a `virsh domcapabilities` CLI
 * invocation.
 *
 * It returns information around supported features and capabilities of this
 * libvirt instance, e.g.
 * * the actual emulator binary path
 * * the supported CPU models
 * * supported virtual device models
 */
static
virDomainCaps *
virCHDriverGetDomainCapabilities(virCHDriver *driver,
                                 const char *machine,
                                 virArch arch,
                                 virDomainVirtType virttype)
{
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    g_autoptr(virDomainCaps) domCaps = NULL;

    if (!(domCaps = virDomainCapsNew(NULL, machine, arch, virttype)))
        return NULL;

    // We initialize the mininum to make Nova happy and announce that we only support CPU pass-through
    domCaps->cpu.hostPassthrough = true;
    domCaps->cpu.hostPassthroughMigratable.report = true;

    // The domain capabilities are meant to represent what is actually
    // supported on the machine were Libvirt is currently running on. Once we
    // e.g. support AMD CPU profiles, we should filter the profiles properly.
    domCaps->cpu.custom = getCpuModels();
    domCaps->os.supported = VIR_TRISTATE_BOOL_YES;
    domCaps->os.firmware.report = false;
    VIR_DOMAIN_CAPS_ENUM_SET(domCaps->os.firmware, VIR_DOMAIN_OS_DEF_FIRMWARE_EFI);
    domCaps->os.loader.supported = VIR_TRISTATE_BOOL_YES;
    domCaps->os.loader.type.report = false;
    domCaps->os.loader.readonly.report = false;
    domCaps->os.loader.secure.report = true;
    VIR_DOMAIN_CAPS_ENUM_SET(domCaps->os.loader.secure,
                             VIR_TRISTATE_BOOL_NO);
    domCaps->video.supported = VIR_TRISTATE_BOOL_YES;
    domCaps->video.modelType.report = true;
    VIR_DOMAIN_CAPS_ENUM_SET(domCaps->video.modelType, VIR_DOMAIN_VIDEO_TYPE_NONE);

    return g_steal_pointer(&domCaps);
}

static char *
chConnectGetDomainCapabilities(virConnectPtr conn,
                               const char *emulatorbin,
                               const char *arch_str,
                               const char *machine,
                               const char *virttype_str,
                               unsigned int flags)
{
    virCHDriver *driver = conn->privateData;
    virArch arch = virArchFromHost();
    virDomainVirtType virttype = VIR_DOMAIN_VIRT_CH;
    g_autoptr(virDomainCaps) domCaps = NULL;

    VIR_DEBUG("Get Domain Capabilities Input: %s %s %s %s", emulatorbin, arch_str, machine, virttype_str);

    virCheckFlags(VIR_CONNECT_GET_DOMAIN_CAPABILITIES_DISABLE_DEPRECATED_FEATURES,
                  NULL);

    if (virConnectGetDomainCapabilitiesEnsureACL(conn) < 0)
        return NULL;

    if (!(domCaps = virCHDriverGetDomainCapabilities(driver,
                                                     machine,
                                                     arch, virttype)))
        return NULL;

    return virDomainCapsFormat(domCaps);
}

static int
chDomainBlockResize(virDomainPtr dom,
                      const char *path,
                      unsigned long long size,
                      unsigned int flags)
{
    virDomainObj *vm;
    virCHDomainObjPrivate *priv;
    int ret = -1;
    g_autofree char *device = NULL;
    virDomainDiskDef *disk = NULL;
    g_autofree char *payload = NULL;
    bool success = false;
    g_autoptr(virJSONValue) resize = NULL;

    DBG("chDomainBlockResize: path:%s size:%lld, flags:%x", path, size, flags);

    virCheckFlags(VIR_DOMAIN_BLOCK_RESIZE_BYTES |
                  VIR_DOMAIN_BLOCK_RESIZE_CAPACITY, -1);

    if ((flags & VIR_DOMAIN_BLOCK_RESIZE_BYTES) == 0) {
        if (size > ULLONG_MAX / 1024) {
            virReportError(VIR_ERR_OVERFLOW,
                           _("size must be less than %1$llu"),
                           ULLONG_MAX / 1024);
            return -1;
        }
        size *= 1024;
    }

    if (!(vm = virCHDomainObjFromDomain(dom)))
        goto cleanup;

    priv = vm->privateData;

    if (virDomainBlockResizeEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (!(disk = virDomainDiskByName(vm->def, path, false))) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("disk '%1$s' was not found in the domain config"), path);
        goto endjob;
    }

    if (chDomainDiskBlockJobIsActive(disk)) {
        virReportError(VIR_ERR_BLOCK_COPY_ACTIVE,
                       _("disk '%1$s' already has an active block copy job"),
                       disk->dst);
        goto endjob;
    }

    if (virStorageSourceIsEmpty(disk->src) || disk->src->readonly) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED,
                       _("can't resize empty or readonly disk '%1$s'"),
                       disk->dst);
        goto endjob;
    }

    if (virStorageSourceGetActualType(disk->src) == VIR_STORAGE_TYPE_VHOST_USER) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "%s",
                       _("block resize is not supported for vhostuser disk"));
        goto endjob;
    }

    if (flags & VIR_DOMAIN_BLOCK_RESIZE_CAPACITY) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "capacity resize is currently not supported");
        goto endjob;
    }

    if (disk->src->format == VIR_STORAGE_FILE_QCOW2 ||
        disk->src->format == VIR_STORAGE_FILE_QED) {
        size = VIR_ROUND_UP(size, 512);
    }

    if (disk->src->sliceStorage) {
        virReportError(VIR_ERR_OPERATION_UNSUPPORTED, "slice storage is not supported");
        goto endjob;
    }

    resize = virJSONValueNewObject();

    if (virJSONValueObjectAppendString(resize, "id", disk->info.alias) < 0) {
        goto endjob;
    }
    if (virJSONValueObjectAppendNumberUlong(resize, "desired_size", size) < 0) {
        goto endjob;
    }

    payload = virJSONValueToString(resize, false);

    success = virCHMonitorPutNoResponse(priv->monitor, URL_VM_RESIZE_DISK, payload) == 0;

    if (success) {
        ret = 0;
    } else {
        DBG("Disk rezise failed. Invalid CH response.");
    }

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

/**
 * Retrieve all supported CPU models for a given architecture e.g. x86_64.
 *
 * Currently, only x86_64 is supported.
 */
static int
chConnectGetCPUModelNames(virConnectPtr conn,
                          const char *archName,
                          char ***models,
                          unsigned int flags)
{
    virArch arch;
    size_t num_models = sizeof(cpu_models) / sizeof(cpu_models[0]);
    size_t i = 0;

    virCheckFlags(0, -1);
    if (virConnectGetCPUModelNamesEnsureACL(conn) < 0)
        return -1;

    if (!(arch = virArchFromString(archName))) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("cannot find architecture %1$s"),
                       archName);
        return -1;
    }

    if (arch != VIR_ARCH_X86_64) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("Unsupported architecture: %1$s. Only x86_64 is supported."),
                       archName);
        return -1;

    }
    if (!models)
        return -1;

    /* One extra NULL entry: the RPC dispatch stores the list in a
     * g_auto(GStrv), whose g_strfreev() cleanup requires NULL
     * termination. */
    *models = g_new0(char *, num_models + 1);

    for (i = 0; i < num_models; i++) {
        (*models)[i] = g_strdup(cpu_models[i]);
    }

    return num_models;
}

/**
 * We need to remember on-going mirror activities. To achieve that, we populate
 * the mirror member of the virDomainDiskDef. The mirror element is created in
 * this function and assigned to the original disk after successfully starting
 * the mirroring mechanism at CH.
 */
static virStorageSource *
chDomainBlockCopyPrepareMirror(virDomainDiskDef *disk,
                               virStorageSource *mirror)
{
    g_autoptr(virStorageSource) mirrorCopy = NULL;

    if (!mirror || !mirror->path || !*mirror->path) {
        virReportError(VIR_ERR_INVALID_ARG, "%s",
                       _("block copy target path is required"));
        return NULL;
    }

    if (mirror->type != VIR_STORAGE_TYPE_FILE) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("block copy destination must use file storage"));
        return NULL;
    }

    /* Currently, CH only supports raw regarding the block mirror API. */
    if (disk->src->type != VIR_STORAGE_TYPE_FILE ||
        disk->src->format != VIR_STORAGE_FILE_RAW) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("block copy requires a raw file source"));
        return NULL;
    }

    if (mirror->format != VIR_STORAGE_FILE_NONE &&
        mirror->format != VIR_STORAGE_FILE_RAW) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("block copy destination must use raw format"));
        return NULL;
    }

    /* The mirror API takes only a path. Reject source options which would
     * otherwise be silently ignored and then adopted by the pivot. */
    if (mirror->fdgroup || mirror->auth || mirror->encryption ||
        mirror->pr || mirror->sliceStorage || mirror->nseclabels ||
        mirror->backingStore || mirror->dataFileStore ||
        mirror->metadataCacheMaxSize || mirror->readonly || mirror->shared) {
        virReportError(VIR_ERR_CONFIG_UNSUPPORTED, "%s",
                       _("unsupported block copy destination source options"));
        return NULL;
    }

    if (!(mirrorCopy = virStorageSourceCopy(mirror, true)) ||
        virStorageSourceInitChainElement(mirrorCopy, disk->src, true) < 0)
        return NULL;

    /* An omitted format must not become auto-detection after a pivot. */
    mirrorCopy->format = VIR_STORAGE_FILE_RAW;

    return g_steal_pointer(&mirrorCopy);
}


static void
chDomainBlockJobRewriteConfigDiskSource(virDomainObj *vm,
                                        virDomainDiskDef *disk,
                                        virStorageSource *newsrc)
{
    virDomainDiskDef *persistDisk = NULL;
    g_autoptr(virStorageSource) copy = NULL;

    if (!vm->newDef) {
        DBG("not updating disk '%s' in persistent definition: no persistent definition",
            disk->dst);
        return;
    }

    if (!(persistDisk = virDomainDiskByTarget(vm->newDef, disk->dst))) {
        DBG("not updating disk '%s' in persistent definition: disk not present",
            disk->dst);
        return;
    }

    if (!virStorageSourceIsSameLocation(disk->src, persistDisk->src)) {
        DBG("not updating disk '%s' in persistent definition: disk source doesn't match",
            disk->dst);
        return;
    }

    if (!(copy = virStorageSourceCopy(newsrc, true)) ||
        virStorageSourceInitChainElement(copy, persistDisk->src, true) < 0) {
        VIR_WARN("Unable to update persistent definition on vm %s after block job",
                 vm->def->name);
        return;
    }

    virObjectUnref(persistDisk->src);
    persistDisk->src = g_steal_pointer(&copy);
}


G_GNUC_UNUSED static int
chDomainBlockPullCommon(virDomainObj *vm,
                        const char *path,
                        virStorageSource *mirror)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(priv->driver);
    virDomainDiskDef *disk;
    g_autofree char *backingPath = NULL;
    g_autoptr(virJSONValue) disk_json = virJSONValueNewObject();
    g_autoptr(virStorageSource) mirrorCopy = NULL;
    int response = -1;
    g_autofree char *payload = NULL;
    int ret = -1;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       "%s",
                       _("Domain must be active but is not"));
        goto endjob;
    }

    if (!(disk = virDomainDiskByName(vm->def, path, false))) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("Could not find disk: %s"),
                       path);
        goto endjob;
    }

    if (chDomainDiskBlockJobIsActive(disk)) {
        virReportError(VIR_ERR_BLOCK_COPY_ACTIVE,
                       _("disk '%1$s' already has an active block copy job"),
                       disk->dst);
        goto endjob;
    }

    if (!(mirrorCopy = chDomainBlockCopyPrepareMirror(disk, mirror)))
        goto endjob;

    DBG("BlockPullCommon: CHV disk id: %s dest path for mirror: %s", disk->info.alias, mirror->path);

    virJSONValueObjectAppendString(disk_json, "id", disk->info.alias);
    virJSONValueObjectAppendString(disk_json, "destination_path", mirror->path);

    payload = virJSONValueToString(disk_json, false);

    response = virCHMonitorPutNoResponse(priv->monitor, URL_VM_DISK_MIRROR_START, payload);

    if (response != 0) {
        DBG("Failed to start disk mirroring. Invalid CH response.");
        goto endjob;
    }

    disk->mirror = g_steal_pointer(&mirrorCopy);
    disk->mirrorState = VIR_DOMAIN_DISK_MIRROR_STATE_NONE;
    disk->mirrorJob = VIR_DOMAIN_BLOCK_JOB_TYPE_COPY;

    if (virDomainObjSave(vm, priv->driver->xmlopt, cfg->stateDir) < 0)
        DBG("Failed to save status on vm %s", vm->def->name);

    ret = 0;

    if (ret < 0)
        goto endjob;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    return ret;
}

static int
chDomainBlockCopy(virDomainPtr dom,
                  const char *disk,
                  const char *destxml,
                  virTypedParameterPtr params,
                  int nparams,
                  unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    virDomainObj *vm;
    int ret = -1;
    g_autoptr(virStorageSource) dest = NULL;

    virCheckFlags(VIR_DOMAIN_BLOCK_COPY_REUSE_EXT, -1);

    if (virTypedParamsValidate(params, nparams,
                               VIR_DOMAIN_BLOCK_COPY_BANDWIDTH,
                               VIR_TYPED_PARAM_ULLONG,
                               VIR_DOMAIN_BLOCK_COPY_GRANULARITY,
                               VIR_TYPED_PARAM_UINT,
                               VIR_DOMAIN_BLOCK_COPY_BUF_SIZE,
                               VIR_TYPED_PARAM_ULLONG,
                               NULL) < 0)
        return -1;

    if (!(flags & VIR_DOMAIN_BLOCK_COPY_REUSE_EXT)) {
        virReportError(VIR_ERR_INVALID_ARG, "%s", _("VIR_DOMAIN_BLOCK_COPY_REUSE_EXT must be set."));
        return -1;
    }

    if (nparams != 0) {
        virReportError(VIR_ERR_INVALID_ARG, "%s", _("Unsupported block copy parameters are passed."));
        return -1;
    }

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainBlockCopyEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (!(dest = virDomainDiskDefParseSource(destxml, driver->xmlopt,
                                             VIR_DOMAIN_DEF_PARSE_INACTIVE)))
        goto cleanup;

    ret = chDomainBlockPullCommon(vm,
                                  disk,
                                  dest);


 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainBlockRebase(virDomainPtr dom,
                    const char *path,
                    const char *base,
                    unsigned long bandwidth,
                    unsigned int flags)
{
    virDomainObj *vm;
    int ret = -1;
    g_autoptr(virStorageSource) dest = NULL;

    virCheckFlags(VIR_DOMAIN_BLOCK_REBASE_REUSE_EXT |
                  VIR_DOMAIN_BLOCK_REBASE_COPY |
                  VIR_DOMAIN_BLOCK_REBASE_COPY_RAW, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainBlockRebaseEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    DBG("chDomainBlockRebase path:%s base:%s bandwitdth:%lu flags:%u", path, base, bandwidth, flags);

    if (!(flags & VIR_DOMAIN_BLOCK_COPY_REUSE_EXT)) {
        virReportError(VIR_ERR_INVALID_ARG, "%s", _("VIR_DOMAIN_BLOCK_COPY_REUSE_EXT must be set."));
        goto cleanup;
    }

    if (bandwidth != 0) {
        VIR_WARN("Setting bandwidth is not supported: %lu", bandwidth);
        goto cleanup;
    }

    if (!(flags & VIR_DOMAIN_BLOCK_REBASE_COPY && flags & VIR_DOMAIN_BLOCK_REBASE_COPY_RAW)) {
        virReportError(VIR_ERR_INVALID_ARG,
                       "%s",
                       _("Only raw copy supported"));
        goto cleanup;
    }

    if (!(dest = virStorageSourceNew()))
        goto cleanup;

    dest->type = VIR_STORAGE_TYPE_FILE;
    dest->path = g_strdup(base);
    dest->format = VIR_STORAGE_FILE_RAW;

    ret = chDomainBlockPullCommon(vm,
                                  path,
                                  dest);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

typedef enum {
    VIR_CH_BLOCKJOB_PHASE_RUNNING = 0,
    VIR_CH_BLOCKJOB_PHASE_READY,
    VIR_CH_BLOCKJOB_PHASE_COMPLETING,
    VIR_CH_BLOCKJOB_PHASE_COMPLETED,
    VIR_CH_BLOCKJOB_PHASE_CANCELLING,
    VIR_CH_BLOCKJOB_PHASE_FAILED,

    VIR_CH_BLOCKJOB_PHASE_LAST
} virCHBlockJobPhase;

VIR_ENUM_DECL(virCHBlockJobPhase);
VIR_ENUM_IMPL(virCHBlockJobPhase,
              VIR_CH_BLOCKJOB_PHASE_LAST,
              "running",
              "ready",
              "completing",
              "completed",
              "cancelling",
              "failed");

typedef struct
{
    virCHBlockJobPhase phase;
    long long unsigned int current_bytes;
    long long unsigned int total_bytes;
} chBlockJobInfo;

static int chBlockJobParseProgress(virJSONValue *json,
                                   chBlockJobInfo *progress)
{
    long long unsigned int tmp_ulong = 0;
    const char *tmp_str = NULL;
    int phase;

    if (virJSONValueGetType(json) != VIR_JSON_TYPE_OBJECT) {
        DBG("Response JSON is not an object");
        return -1;
    }
    if (virJSONValueObjectGetNumberUlong(json, "copied_bytes", &tmp_ulong) < 0) {
        DBG("Could not retrieve 'copied_bytes' from json object");
        return -1;
    }
    progress->current_bytes = tmp_ulong;

    if (virJSONValueObjectGetNumberUlong(json, "total_bytes", &tmp_ulong) < 0) {
        DBG("Could not retrieve 'total_bytes' from json object");
        return -1;
    }
    progress->total_bytes = tmp_ulong;

    tmp_str = virJSONValueObjectGetString(json, "phase");

    if (!tmp_str) {
        DBG("Could not retrieve 'phase' from json object");
        return -1;
    }

    if ((phase = virCHBlockJobPhaseTypeFromString(tmp_str)) < 0) {
        virReportError(VIR_ERR_INTERNAL_ERROR,
                       _("unknown block copy phase '%1$s'"), tmp_str);
        return -1;
    }

    progress->phase = phase;

    return 0;
}

/**
 * chDomainBlockJobRefresh
 *
 * Query CH and synchronize mirror readiness with the current job phase.
 * The caller must hold the domain lock and a VIR_JOB_MODIFY job. The monitor
 * is authoritative, allowing recovery after a lost READY event or an
 * unsuccessful runtime status save.
 *
 * Set mirrorState to READY only when CH reports ready, otherwise to NONE.
 * On a state change, emit a block job READY event if entering READY and save
 * the updated runtime status. A save failure is logged but is not fatal.
 * This function does not cancel failed jobs or change the disk source.
 *
 * Returns 0 on success, or -1 if the query or response parsing fails.
 * On failure, cached mirror state and @info remain unchanged.
 */
static int
chDomainBlockJobRefresh(virDomainObj *vm,
                        virDomainDiskDef *disk,
                        virDomainBlockJobInfoPtr info)
{
    virCHDomainObjPrivate *priv = vm->privateData;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(priv->driver);
    g_autoptr(virJSONValue) request = virJSONValueNewObject();
    g_autoptr(virJSONValue) response = NULL;
    g_autofree char *payload = NULL;
    chBlockJobInfo progress = {0};
    virDomainDiskMirrorState state;

    if (virJSONValueObjectAppendString(request, "id", disk->info.alias) < 0)
        return -1;

    payload = virJSONValueToString(request, false);
    if (!(response = virCHMonitorPut(priv->monitor,
                                    URL_VM_DISK_MIRROR_STATUS, payload))) {
        virReportError(VIR_ERR_OPERATION_FAILED,
                       _("failed to query block copy state for disk '%1$s'"),
                       disk->dst);
        return -1;
    }

    if (chBlockJobParseProgress(response, &progress) < 0)
        return -1;

    state = progress.phase == VIR_CH_BLOCKJOB_PHASE_READY ?
        VIR_DOMAIN_DISK_MIRROR_STATE_READY : VIR_DOMAIN_DISK_MIRROR_STATE_NONE;

    if (disk->mirrorState != state) {
        disk->mirrorState = state;

        if (state == VIR_DOMAIN_DISK_MIRROR_STATE_READY)
            virCHDomainBlockJobEmitEvents(priv->driver, vm, disk,
                                          VIR_DOMAIN_BLOCK_JOB_READY);

        if (virDomainObjSave(vm, priv->driver->xmlopt, cfg->stateDir) < 0)
            VIR_WARN("Failed to save refreshed block copy state for domain '%s'",
                     vm->def->name);
    }

    if (info) {
        info->type = VIR_DOMAIN_BLOCK_JOB_TYPE_COPY;
        info->cur = progress.current_bytes;
        info->end = progress.total_bytes;
        info->bandwidth = 0;
    }

    return 0;
}

static int
chDomainGetBlockJobInfo(virDomainPtr dom,
                        const char *path,
                        virDomainBlockJobInfoPtr info,
                        unsigned int flags)
{
    virDomainObj *vm;
    virDomainDiskDef *disk;
    int ret = -1;

    virCheckFlags(VIR_DOMAIN_BLOCK_JOB_INFO_BANDWIDTH_BYTES, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainGetBlockJobInfoEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (!(disk = virDomainDiskByName(vm->def, path, false))) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("disk '%1$s' not found in domain"), path);
        goto endjob;
    }

    if (!chDomainDiskBlockJobIsActive(disk)) {
        ret = 0;
        goto endjob;
    }

    if (chDomainBlockJobRefresh(vm, disk, info) < 0)
        goto endjob;

    ret = 1;

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

static int
chDomainBlockJobAbort(virDomainPtr dom,
                      const char *path,
                      unsigned int flags)
{
    virCHDriver *driver = dom->conn->privateData;
    g_autoptr(virCHDriverConfig) cfg = virCHDriverGetConfig(driver);
    virDomainDiskDef *disk = NULL;
    bool pivot = !!(flags & VIR_DOMAIN_BLOCK_JOB_ABORT_PIVOT);
    g_autofree char *payload = NULL;
    virCHDomainObjPrivate *priv = NULL;
    g_autoptr(virJSONValue) disk_json = virJSONValueNewObject();
    g_autoptr(virJSONValue) response = NULL;
    int ret = -1;
    virDomainObj *vm;

    virCheckFlags(VIR_DOMAIN_BLOCK_JOB_ABORT_PIVOT, -1);

    if (!(vm = virCHDomainObjFromDomain(dom)))
        return -1;

    if (virDomainBlockJobAbortEnsureACL(dom->conn, vm->def) < 0)
        goto cleanup;

    priv = vm->privateData;

    if (pivot) {
        DBG("Pivot storage migration for target %s", path);
    } else {
        DBG("Cancel storage migration for target %s", path);
    }

    if (virDomainObjBeginJob(vm, VIR_JOB_MODIFY) < 0)
        goto cleanup;

    if (virDomainObjCheckActive(vm) < 0)
        goto endjob;

    if (!(disk = virDomainDiskByName(vm->def, path, false)))
        goto endjob;

    if (!disk->mirror ||
        disk->mirrorJob != VIR_DOMAIN_BLOCK_JOB_TYPE_COPY) {
        virReportError(VIR_ERR_INVALID_ARG,
                       _("disk %1$s does not have an active block copy job"),
                       disk->dst);
        goto endjob;
    }

    virJSONValueObjectAppendString(disk_json, "id", disk->info.alias);

    payload = virJSONValueToString(disk_json, false);

    if (pivot) {
        if (chDomainBlockJobRefresh(vm, disk, NULL) < 0)
            goto endjob;

        if (disk->mirrorState != VIR_DOMAIN_DISK_MIRROR_STATE_READY) {
            virReportError(VIR_ERR_OPERATION_INVALID,
                           _("block copy for disk '%1$s' is not ready to complete"),
                           disk->dst);
            goto endjob;
        }

        ret = virCHMonitorPutNoResponse(priv->monitor, URL_VM_DISK_MIRROR_COMPLETE, payload);
    } else {
        ret = virCHMonitorPutNoResponse(priv->monitor, URL_VM_DISK_MIRROR_CANCEL, payload);
        if (ret != 0) {
            /* Keep the mirror bookkeeping: CH still mirrors the disk. */
            virReportError(VIR_ERR_OPERATION_FAILED,
                           _("failed to cancel block copy for disk '%1$s'"),
                           disk->dst);
            goto endjob;
        }
        /* Clear the pointer together with the unref: the disk def stays
         * live and the next XML format would otherwise read the freed
         * mirror source. */
        disk->mirrorState = VIR_DOMAIN_DISK_MIRROR_STATE_NONE;
        disk->mirrorJob = VIR_DOMAIN_BLOCK_JOB_TYPE_UNKNOWN;
        g_clear_pointer(&disk->mirror, virObjectUnref);

        if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0)
            DBG("Failed to save status on vm %s", vm->def->name);

        virCHDomainBlockJobEmitEvents(driver, vm, disk,
                                      VIR_DOMAIN_BLOCK_JOB_CANCELED);
        goto endjob;
    }

    if (ret != 0) {
        DBG("Failed to pivot to new disk source");
        goto endjob;
    }

    chDomainBlockJobRewriteConfigDiskSource(vm, disk, disk->mirror);

    virObjectUnref(disk->src);
    disk->src = g_steal_pointer(&disk->mirror);
    disk->mirrorState = VIR_DOMAIN_DISK_MIRROR_STATE_NONE;
    disk->mirrorJob = VIR_DOMAIN_BLOCK_JOB_TYPE_UNKNOWN;

    if (virDomainObjSave(vm, driver->xmlopt, cfg->stateDir) < 0)
        DBG("Failed to save status on vm %s", vm->def->name);

    if (vm->newDef &&
        virDomainDefSave(vm->newDef, driver->xmlopt, cfg->configDir) < 0)
        DBG("Failed to save config of vm %s", vm->def->name);

    virCHDomainBlockJobEmitEvents(driver, vm, disk,
                                  VIR_DOMAIN_BLOCK_JOB_COMPLETED);

 endjob:
    virDomainObjEndJob(vm);

 cleanup:
    virDomainObjEndAPI(&vm);
    return ret;
}

/* Function Tables */
static virHypervisorDriver chHypervisorDriver = {
    .name = "CH",
    .connectURIProbe = chConnectURIProbe,
    .connectOpen = chConnectOpen,                           /* 7.5.0 */
    .connectClose = chConnectClose,                         /* 7.5.0 */
    .connectGetType = chConnectGetType,                     /* 7.5.0 */
    .connectGetVersion = chConnectGetVersion,               /* 7.5.0 */
    .connectGetHostname = chConnectGetHostname,             /* 7.5.0 */
    .connectNumOfDomains = chConnectNumOfDomains,           /* 7.5.0 */
    .connectListAllDomains = chConnectListAllDomains,       /* 7.5.0 */
    .connectListDomains = chConnectListDomains,             /* 7.5.0 */
    .connectGetCapabilities = chConnectGetCapabilities,     /* 7.5.0 */
    .connectSupportsFeature = chConnectSupportsFeature,     /* 8.1.0 */
    .domainCreateXML = chDomainCreateXML,                   /* 7.5.0 */
    .domainCreate = chDomainCreate,                         /* 7.5.0 */
    .domainCreateWithFlags = chDomainCreateWithFlags,       /* 7.5.0 */
    .domainGetJobInfo = chDomainGetJobInfo,                 /* 11.4.0 */
    .domainGetJobStats = chDomainGetJobStats,               /* 11.4.0 */
    .domainAbortJob = chDomainAbortJob,                     /* 12.1.0 */
    .domainShutdown = chDomainShutdown,                     /* 7.5.0 */
    .domainShutdownFlags = chDomainShutdownFlags,           /* 7.5.0 */
    .domainReboot = chDomainReboot,                         /* 7.5.0 */
    .domainSuspend = chDomainSuspend,                       /* 7.5.0 */
    .domainResume = chDomainResume,                         /* 7.5.0 */
    .domainDestroy = chDomainDestroy,                       /* 7.5.0 */
    .domainDestroyFlags = chDomainDestroyFlags,             /* 7.5.0 */
    .domainDefineXML = chDomainDefineXML,                   /* 7.5.0 */
    .domainDefineXMLFlags = chDomainDefineXMLFlags,         /* 7.5.0 */
    .domainUndefine = chDomainUndefine,                     /* 7.5.0 */
    .domainUndefineFlags = chDomainUndefineFlags,           /* 7.5.0 */
    .domainLookupByID = chDomainLookupByID,                 /* 7.5.0 */
    .domainLookupByUUID = chDomainLookupByUUID,             /* 7.5.0 */
    .domainLookupByName = chDomainLookupByName,             /* 7.5.0 */
    .domainGetState = chDomainGetState,                     /* 7.5.0 */
    .domainGetXMLDesc = chDomainGetXMLDesc,                 /* 7.5.0 */
    .domainGetInfo = chDomainGetInfo,                       /* 7.5.0 */
    .domainIsActive = chDomainIsActive,                     /* 7.5.0 */
    .domainIsPersistent = chDomainIsPersistent,             /* 7.5.0 */
    .domainOpenConsole = chDomainOpenConsole,               /* 7.8.0 */
    .nodeGetInfo = chNodeGetInfo,                           /* 7.5.0 */
    .domainGetVcpus = chDomainGetVcpus,                     /* 8.0.0 */
    .domainGetVcpusFlags = chDomainGetVcpusFlags,           /* 8.0.0 */
    .domainGetMaxVcpus = chDomainGetMaxVcpus,               /* 8.0.0 */
    .domainGetVcpuPinInfo = chDomainGetVcpuPinInfo,         /* 8.0.0 */
    .domainPinVcpu = chDomainPinVcpu,                       /* 8.1.0 */
    .domainPinVcpuFlags = chDomainPinVcpuFlags,             /* 8.1.0 */
    .domainPinEmulator = chDomainPinEmulator,               /* 8.1.0 */
    .domainGetEmulatorPinInfo = chDomainGetEmulatorPinInfo, /* 8.1.0 */
    .nodeGetCPUMap = chNodeGetCPUMap,                       /* 8.0.0 */
    .domainSetNumaParameters = chDomainSetNumaParameters,   /* 8.1.0 */
    .domainGetNumaParameters = chDomainGetNumaParameters,   /* 8.1.0 */
    .domainSave = chDomainSave,                             /* 10.2.0 */
    .domainSaveFlags = chDomainSaveFlags,                   /* 10.2.0 */
    .domainSaveImageGetXMLDesc = chDomainSaveImageGetXMLDesc,   /* 10.2.0 */
    .domainManagedSave = chDomainManagedSave,               /* 10.2.0 */
    .domainManagedSaveRemove = chDomainManagedSaveRemove,   /* 10.2.0 */
    .domainManagedSaveGetXMLDesc = chDomainManagedSaveGetXMLDesc,   /* 10.2.0 */
    .domainHasManagedSaveImage = chDomainHasManagedSaveImage,   /* 10.2.0 */
    .domainRestore = chDomainRestore,                       /* 10.2.0 */
    .domainRestoreFlags = chDomainRestoreFlags,             /* 10.2.0 */
    .nodeGetMemoryStats = chNodeGetMemoryStats,             /* 10.10.0 */
    .connectDomainEventRegisterAny = chConnectDomainEventRegisterAny,       /* 10.10.0 */
    .connectDomainEventDeregisterAny = chConnectDomainEventDeregisterAny,   /* 10.10.0 */
    .domainInterfaceAddresses = chDomainInterfaceAddresses, /* 11.0.0 */
    .domainMigrateBegin3 = chDomainMigrateBegin3, /* 11.4.0 */
    .domainMigrateBegin3Params = chDomainMigrateBegin3Params, /* 11.4.0 */
    .domainMigratePrepare3 = chDomainMigratePrepare3, /* 11.4.0 */
    .domainMigratePrepare3Params = chDomainMigratePrepare3Params, /* 11.4.0 */
    .domainMigratePerform3 = chDomainMigratePerform3, /* 11.4.0 */
    .domainMigratePerform3Params = chDomainMigratePerform3Params, /* 11.4.0 */
    .domainMigrateFinish3 = chDomainMigrateFinish3, /* 11.4.0 */
    .domainMigrateFinish3Params = chDomainMigrateFinish3Params, /* 11.4.0 */
    .domainMigrateConfirm3 = chDomainMigrateConfirm3, /* 11.4.0 */
    .domainMigrateConfirm3Params = chDomainMigrateConfirm3Params, /* 11.4.0 */
    .domainAttachDevice = chDomainAttachDevice, /* 11.4.0 */
    .domainAttachDeviceFlags = chDomainAttachDeviceFlags, /* 11.4.0 */
    .domainDetachDevice = chDomainDetachDevice, /* 11.4.0 */
    .domainDetachDeviceFlags = chDomainDetachDeviceFlags, /* 11.4.0 */
    .connectGetDomainCapabilities = chConnectGetDomainCapabilities, /* 11.4.0 */
    .domainBlockResize = chDomainBlockResize, /* 11.4.0 */
    .connectGetCPUModelNames = chConnectGetCPUModelNames, /* 11.4.0 */
    .domainBlockRebase = chDomainBlockRebase, /* 12.2.0 */
    .domainBlockCopy = chDomainBlockCopy, /* 12.2.0 */
    .domainBlockJobAbort = chDomainBlockJobAbort, /* 12.2.0 */
    .domainGetBlockJobInfo = chDomainGetBlockJobInfo, /* 12.2.0 */
    .connectGetAllDomainStats = chConnectGetAllDomainStats, /* 12.7.0 */
    .domainMemoryStats = chDomainMemoryStats,               /* 12.7.0 */
};

static virConnectDriver chConnectDriver = {
    .localOnly = true,
    .uriSchemes = (const char *[]){"ch", NULL},
    .hypervisorDriver = &chHypervisorDriver,
};

static virStateDriver chStateDriver = {
    .name = "cloud-hypervisor",
    .stateInitialize = chStateInitialize,
    .stateCleanup = chStateCleanup,
    .stateReload = chStateReload,
    .stateStop = chStateStop,
    .stateShutdownPrepare = chStateShutdownPrepare,
    .stateShutdownWait = chStateShutdownWait,
};

int chRegister(void)
{
    if (virRegisterConnectDriver(&chConnectDriver, true) < 0)
        return -1;
    if (virRegisterStateDriver(&chStateDriver) < 0)
        return -1;
    return 0;
}
