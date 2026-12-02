import json
import re
import shlex
import string
import textwrap
import time
import unittest
from typing import TYPE_CHECKING

# Following import statement allows for proper python IDE support and proper
# nix build support. The duplicate listing of imported functions is a bit
# unfortunate, but it seems to be the best compromise. This way the python IDE
# support works out of the box in VSCode and IntelliJ without requiring
# additional IDE configuration.
try:
    from ..test_helper.test_helper import (  # type: ignore
        DOMMEMSTAT_FIELDS,
        DOMSTATS_FIELDS,
        NET_HOST_COUNTERS,
        VALUE_BLOCK_FIELDS,
        VALUE_CPU_FIELDS,
        VALUE_DOMMEMSTAT_FIELDS,
        VALUE_INTERFACE_FIELDS,
        JUnitTestRunner,
        LibvirtTestsBase,
        PciBdf,
        assert_domain_domstate,
        assert_nested_cirros_connectivity,
        assert_reported_unsigned_values,
        capture_libvirt_events,
        get_attached_labeled_disks,
        get_ch_memory_actual,
        get_disk_sizes,
        get_domain_pid,
        get_domain_tap_name,
        get_host_tap_statistics,
        get_process_statistics,
        get_required_statistics,
        get_statistics,
        get_vcpu_affinity,
        get_vcpu_tid,
        get_vcpu_wait,
        hotplug,
        hotplug_fail,
        initialControllerVMSetup,
        number_of_devices,
        number_of_network_devices,
        parse_devices_from_dom_def,
        pci_devices_by_bdf,
        restart_virtchd,
        setup_nested_cirros,
        ssh,
        start_net_capture,
        stop_net_capture_and_assert_migration_announcements,
        unsigned_value_in_interval,
        vcpu_affinity_checks,
        vm_unresponsive,
        wait_for_guest_pci_device_enumeration,
        wait_for_ssh,
        wait_until_succeed,
    )
except Exception:
    if not TYPE_CHECKING:
        from test_helper import (
            DOMMEMSTAT_FIELDS,
            DOMSTATS_FIELDS,
            NET_HOST_COUNTERS,
            VALUE_BLOCK_FIELDS,
            VALUE_CPU_FIELDS,
            VALUE_DOMMEMSTAT_FIELDS,
            VALUE_INTERFACE_FIELDS,
            JUnitTestRunner,
            LibvirtTestsBase,
            PciBdf,
            assert_domain_domstate,
            assert_nested_cirros_connectivity,
            assert_reported_unsigned_values,
            capture_libvirt_events,
            get_attached_labeled_disks,
            get_ch_memory_actual,
            get_disk_sizes,
            get_domain_pid,
            get_domain_tap_name,
            get_host_tap_statistics,
            get_process_statistics,
            get_required_statistics,
            get_statistics,
            get_vcpu_affinity,
            get_vcpu_tid,
            get_vcpu_wait,
            hotplug,
            hotplug_fail,
            initialControllerVMSetup,
            number_of_devices,
            number_of_network_devices,
            parse_devices_from_dom_def,
            pci_devices_by_bdf,
            restart_virtchd,
            setup_nested_cirros,
            ssh,
            start_net_capture,
            stop_net_capture_and_assert_migration_announcements,
            unsigned_value_in_interval,
            vcpu_affinity_checks,
            vm_unresponsive,
            wait_for_guest_pci_device_enumeration,
            wait_for_ssh,
            wait_until_succeed,
        )

# pyright: reportPossiblyUnboundVariable=false

# Following is required to allow proper linting of the python code in IDEs.
# Because certain functions like start_all() and certain objects like computeVM
# or other machines are added by Nix, we need to provide certain stub objects
# in order to allow the IDE to lint the python code successfully.
if "start_all" not in globals():
    from ..test_helper.test_helper.nixos_test_stubs import (  # type: ignore
        controllerVM,
    )

# Paths where we can find the libvirt domain configuration XML files
DOMAIN_DEF_PERSISTENT_PATH = "/var/lib/libvirt/ch/testvm.xml"
DOMAIN_DEF_TRANSIENT_PATH = "/var/run/libvirt/ch/testvm.xml"


class LibvirtTests(LibvirtTestsBase):  # type: ignore
    def __init__(self, methodName):
        super().__init__(methodName, controllerVM)

    # None of the test cases need the computeVM, so we don't start it.
    @classmethod
    def setUpClass(cls):
        controllerVM.start()
        initialControllerVMSetup(controllerVM, with_compute_vm=False)

    def test_statistics(self):
        """
        Check that required domain and memory statistics are available and
        well-formed, and that vCPU affinity is reported. The required fields
        are listed in test_helper.py:DOMSTATS_FIELDS and
        test_helper.py:DOMMEMSTAT_FIELDS; they cover customer requirements,
        rather than all statistics supported by Libvirt.

        For both explicit-domain and all-domains requests, verify that
        --enforce accepts supported statistics and rejects unsupported groups.
        Without --enforce, unsupported groups must be ignored.

        TODO: To let this test pass, there are commented fields in
        DOMSTATS_FIELDS and DOMMEMSTAT_FIELDS. These should be enabled as soon
        as we support them.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        self.addCleanup(controllerVM.execute, "virsh destroy testvm")
        wait_for_ssh(controllerVM)

        invalid = []
        for command, expected in (
            (
                "virsh domstats testvm --cpu-total --vcpu --block --interface",
                DOMSTATS_FIELDS,
            ),
            ("virsh dommemstat testvm", DOMMEMSTAT_FIELDS),
        ):
            values, unavailable = get_statistics(controllerVM, command, expected)
            invalid.extend(unavailable)
            if not unavailable:
                invalid.extend(assert_reported_unsigned_values(values, expected))

        status, vcpuinfo = controllerVM.execute("virsh vcpuinfo testvm")
        if status != 0:
            error = " ".join(vcpuinfo.split()) or f"exit status {status}"
            invalid.append(f"virsh vcpuinfo: cpuAffinity: unavailable ({error})")
        else:
            affinity = re.search(r"^CPU Affinity:\s*(\S.*)$", vcpuinfo, re.MULTILINE)
            if affinity is None or not set(affinity.group(1)) <= {"y", "-"}:
                invalid.append("virsh vcpuinfo: cpuAffinity: not reported")

        if invalid:
            self.fail("Statistics not properly reported:\n" + "\n".join(invalid))

        # Exercise both the explicit-domain and all-domains API paths.
        for domain in ("testvm", ""):
            command = f"virsh domstats {domain}"
            for options in ("--cpu-total --enforce", "--enforce"):
                output = controllerVM.succeed(f"{command} {options}")
                self.assertIn("Domain: 'testvm'", output)
                self.assertRegex(output, r"(?m)^\s+cpu.time=\d+$")

            # State statistics are unsupported by CH. Without enforcement,
            # they must be ignored while supported CPU statistics are returned.
            output = controllerVM.succeed(f"{command} --cpu-total --state")
            self.assertRegex(output, r"(?m)^\s+cpu.time=\d+$")
            self.assertNotRegex(output, r"(?m)^\s+state\.")

            # With enforcement, we expect an error message for unimplemented
            # statistics
            status, output = controllerVM.execute(
                f"{command} --cpu-total --state --enforce 2>&1"
            )
            self.assertNotEqual(status, 0, output)
            self.assertIn(
                "Stats types bits 0x1 are not supported by this daemon", output
            )

    def test_statistics_multiple_domains(self):
        """domstats must return statistics for every running domain without hanging."""
        # Give the second domain its own disk and UUID. It does not need a
        # network interface, which would otherwise reuse testvm's TAP device,
        # or a serial, which would otherwise reuse testvm's TCP port and log.
        second_disk = "/var/lib/libvirt/storage-pools/nfs-share/nixos-second.img"
        self.addCleanup(controllerVM.succeed, f"rm -f {second_disk} /tmp/second.xml")
        controllerVM.succeed(f"cp /etc/nixos.img {second_disk}")
        controllerVM.succeed(f"chmod 0666 {second_disk}")
        # Use 512 MiB for the second guest to leave room in the 4 GiB host.
        controllerVM.succeed(
            "sed -e 's|<name>testvm</name>|<name>second</name>|' "
            "-e '/<uuid>/d' "
            "-e 's/nixos.img/nixos-second.img/' "
            "-e '/<memory /s/>.*</>524288</' "
            "-e '/<currentMemory /s/>.*</>524288</' "
            r"-e '/<interface /,/<\/interface>/d' "
            r"-e '/<serial /,/<\/serial>/d' "
            "/etc/domain-chv.xml > /tmp/second.xml"
        )
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh define /tmp/second.xml")
        for domain in ("testvm", "second"):
            controllerVM.succeed(f"virsh start {domain}")
            assert_domain_domstate(controllerVM, "running", domain)

        for command in ("virsh domstats", "virsh domstats testvm second"):
            output = controllerVM.succeed(command, timeout=15)
            records = output.strip().split("\n\n")
            self.assertCountEqual(
                [record.splitlines()[0] for record in records],
                ["Domain: 'testvm'", "Domain: 'second'"],
            )
            for record in records:
                self.assertRegex(record, r"(?m)^\s+cpu.time=\d+$")

    def test_statistics_values_cpu(self):
        """
        Check CPU, vCPU wait, and vCPU affinity source values.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        pid = get_domain_pid(controllerVM)

        vcpu_tid = get_vcpu_tid(controllerVM, pid, 0)

        process_before = get_process_statistics(controllerVM, pid)
        vcpu_wait_before = get_vcpu_wait(controllerVM, pid, vcpu_tid)

        domstats = get_required_statistics(
            controllerVM,
            "virsh domstats testvm --cpu-total --vcpu",
            VALUE_CPU_FIELDS,
        )

        process_after = get_process_statistics(controllerVM, pid)
        vcpu_wait_after = get_vcpu_wait(controllerVM, pid, vcpu_tid)

        clock_ticks = int(process_before["clock_ticks"])
        tick_ns = 1_000_000_000 // clock_ticks
        expected = {
            "cpu.user": (
                int(process_before["user_ticks"]) * tick_ns,
                int(process_after["user_ticks"]) * tick_ns,
            ),
            "cpu.system": (
                int(process_before["system_ticks"]) * tick_ns,
                int(process_after["system_ticks"]) * tick_ns,
            ),
        }
        expected["cpu.time"] = (
            expected["cpu.user"][0] + expected["cpu.system"][0],
            expected["cpu.user"][1] + expected["cpu.system"][1],
        )
        for field, (before, after) in expected.items():
            self.assertTrue(
                unsigned_value_in_interval(domstats[field], before, after),
                f"{field} is outside host process interval [{before}, {after}]",
            )
        self.assertEqual(
            int(domstats["cpu.time"]),
            int(domstats["cpu.user"]) + int(domstats["cpu.system"]),
        )
        self.assertTrue(
            unsigned_value_in_interval(
                domstats["vcpu.0.wait"], vcpu_wait_before, vcpu_wait_after
            ),
            "vcpu.0.wait is outside the vCPU schedstat interval",
        )

        for field, command in (
            ("vcpu.current", "virsh vcpucount testvm --live"),
            ("vcpu.maximum", "virsh vcpucount testvm --maximum"),
        ):
            count = controllerVM.succeed(command).strip()
            self.assertEqual(domstats[field], count, f"{field} differs from {command}")

        vcpuinfo = controllerVM.succeed("virsh vcpuinfo testvm")
        affinity = re.search(r"^CPU Affinity:\s*(\S.*)$", vcpuinfo, re.MULTILINE)
        assert affinity is not None, f"no CPU Affinity in vcpuinfo:\n{vcpuinfo}"
        host_affinity = get_vcpu_affinity(controllerVM, pid, vcpu_tid)
        reported_affinity = {
            # Libvirt reports a y for every allowed pCPU where the vCPU can run
            # on, e.g. yyyy for a 4 core system and the vcpu is allowed to run
            # on all
            cpu
            for cpu, allowed in enumerate(affinity.group(1))
            if allowed == "y"
        }
        self.assertEqual(reported_affinity, host_affinity)

    def test_statistics_values_block(self):
        """Check block storage size statistics against the host backing file."""
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        ssh(
            controllerVM,
            "dd if=/dev/zero of=/tmp/libvirt-statistics bs=1M count=8 conv=fsync status=none",
        )
        disk_before = get_disk_sizes(controllerVM)

        domstats = get_required_statistics(
            controllerVM,
            "virsh domstats testvm --block",
            VALUE_BLOCK_FIELDS,
        )
        disk_after = get_disk_sizes(controllerVM)

        # Compare each statistic with its own backing-file value. In
        # particular, allocation is based on st_blocks and may be larger than
        # the st_size-based physical size and capacity.
        for field in VALUE_BLOCK_FIELDS:
            source_field = field.rsplit(".", 1)[1]
            before, after = sorted(
                (disk_before[source_field], disk_after[source_field])
            )
            self.assertTrue(
                unsigned_value_in_interval(domstats[field], before, after),
                f"{field} is outside host disk interval [{before}, {after}]",
            )

    def test_statistics_values_interface(self):
        """
        Check interface statistics against the host TAP device.
        We check if the values returned by calling Libvirt are in the range of
        what we retrieve from the host before and after asking Libvirt.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        tap_name = get_domain_tap_name(controllerVM)
        tap_before = get_host_tap_statistics(controllerVM, tap_name)

        domstats = get_required_statistics(
            controllerVM,
            "virsh domstats testvm --interface",
            VALUE_INTERFACE_FIELDS,
        )
        tap_after = get_host_tap_statistics(controllerVM, tap_name)

        for field, host_counter in NET_HOST_COUNTERS.items():
            before = int(tap_before[host_counter])
            after = int(tap_after[host_counter])
            self.assertTrue(
                unsigned_value_in_interval(domstats[field], before, after),
                f"{field} is outside host TAP {tap_name} interval [{before}, {after}]",
            )

    def test_statistics_values_memory(self):
        """
        Check actual memory and RSS against CH and host process values.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        pid = get_domain_pid(controllerVM)

        dommemstat = get_required_statistics(
            controllerVM,
            "virsh dommemstat testvm",
            VALUE_DOMMEMSTAT_FIELDS,
        )
        process_stats = get_process_statistics(controllerVM, pid)

        actual = get_ch_memory_actual(controllerVM)

        self.assertEqual(int(dommemstat["actual"]), actual)

        reference = (
            int(process_stats["rss_pages"]) * int(process_stats["page_size"]) // 1024
        )
        reported = int(dommemstat["rss"])

        # RSS can change between the libvirt query and the /proc sample.
        # We apply some tolerance to account for that. We should still uncover
        # errors like a complete unit mismatch and similar.
        tolerance_kib = max(4 * 1024, reference // 20)
        self.assertLessEqual(
            abs(reported - reference),
            tolerance_kib,
            f"RSS mismatch for PID {pid}: libvirt={reported} KiB, "
            f"/proc={reference} KiB, tolerance={tolerance_kib} KiB",
        )

    def test_network_offloads(self):
        """Check default offloads in CH and the guest's negotiated features."""
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        info = json.loads(
            controllerVM.succeed(
                "ch-remote --api-socket /run/libvirt/ch/testvm-socket info"
            )
        )
        networks = info["config"]["net"]
        self.assertEqual(len(networks), 1)
        network = networks[0]
        for option in ("offload_csum", "offload_tso", "offload_ufo"):
            self.assertIs(network[option], True, f"CH must enable {option}")

        links = json.loads(ssh(controllerVM, "ip -j link show"))
        interfaces = [
            link["ifname"] for link in links if link.get("address") == network["mac"]
        ]
        self.assertEqual(len(interfaces), 1)
        features = ssh(controllerVM, f"ethtool -k {shlex.quote(interfaces[0])}")
        for feature in (
            "rx-checksumming",
            "tx-checksum-ip-generic",
            "tx-tcp-segmentation",
            "tx-tcp6-segmentation",
        ):
            self.assertRegex(
                features,
                rf"(?m)^\s*{re.escape(feature)}: on(?:\s|$)",
                f"Guest must enable {feature}",
            )

    def test_network_hotplug_transient_vm_restart(self):
        """
        Test whether we can attach a network device without the --persistent
        parameter, which means the device should disappear if the vm is destroyed
        and later restarted.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        num_net_devices_old = number_of_network_devices(controllerVM)

        # Add a transient network device, i.e. the device should disappear
        # when the VM is destroyed and restarted.
        hotplug(controllerVM, "virsh attach-device testvm /etc/new_interface.xml")

        controllerVM.succeed("virsh destroy testvm")

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_net_devices_old,
            "number of network devices should match",
        )

    def test_network_hotplug_persistent_vm_restart(self):
        """
        Test whether we can attach a network device with the --persistent
        parameter, which means the device should reappear if the vm is destroyed
        and later restarted.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        num_net_devices_old = number_of_network_devices(controllerVM)

        # Add a persistent network device, i.e. the device should re-appear
        # when the VM is destroyed and restarted.
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface.xml --persistent",
        )

        controllerVM.succeed("virsh destroy testvm")

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_net_devices_old + 1,
            "number of network devices should match",
        )

    def test_network_hotplug_persistent_transient_detach_vm_restart(self):
        """
        Test whether we can attach a network device with the --persistent
        parameter, and detach it without the parameter. When we then destroy and
        restart the VM, the device should re-appear.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        num_net_devices_old = number_of_network_devices(controllerVM)

        # Add a persistent network device, i.e. the device should re-appear
        # when the VM is destroyed and restarted.
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface.xml --persistent",
        )

        num_net_devices_new = number_of_network_devices(controllerVM)
        self.assertEqual(
            num_net_devices_new,
            num_net_devices_old + 1,
            "number of network devices should match",
        )

        # Transiently detach the device. It should re-appear when the VM is restarted.
        hotplug(controllerVM, "virsh detach-device testvm /etc/new_interface.xml")
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_net_devices_old,
            "number of network devices should match",
        )

        controllerVM.succeed("virsh destroy testvm")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_net_devices_new,
            "number of network devices should match",
        )

    def test_network_hotplug_attach_detach_transient(self):
        """
        Test whether we can attach a network device without the --persistent
        parameter, and detach it. After detach, the device should disappear from
        the VM.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        num_devices_old = number_of_network_devices(controllerVM)

        hotplug(controllerVM, "virsh attach-device testvm /etc/new_interface.xml")
        hotplug(controllerVM, "virsh detach-device testvm /etc/new_interface.xml")
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_devices_old,
            "number of network devices should match",
        )

    def test_network_hotplug_attach_detach_persistent(self):
        """
        Test whether we can attach a network device with the --persistent
        parameter, and then detach it. After detach, the device should disappear from
        the VM.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        num_devices_old = number_of_network_devices(controllerVM)

        hotplug(
            controllerVM,
            "virsh attach-device --persistent testvm /etc/new_interface.xml",
        )
        hotplug(
            controllerVM,
            "virsh detach-device --persistent testvm /etc/new_interface.xml",
        )
        self.assertEqual(
            number_of_network_devices(controllerVM),
            num_devices_old,
            "number of network devices should match",
        )

    def test_failed_disk_hotplug_releases_pci_slot(self):
        """
        Failed disk attachments must not exhaust the live PCI allocator.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        disk_path = "/tmp/disk.raw"
        attach = (
            "virsh attach-disk testvm "
            f"{disk_path} vdb --targetbus virtio "
            "--persistent --subdriver raw 2>&1"
        )
        original_xml = controllerVM.succeed("virsh dumpxml testvm")

        # The backing file is missing. Retry more times than the 31 usable
        # PCI slots to expose reservations leaked on failed attachment.
        # The number 31 comes from the following fact: cloud-hypervisor
        # with a single pci segment has exactly one bus. One bus can hold
        # up to 32 devices. Device zero is always the host bridge, thus,
        # we have 31 remaining slots.
        for _ in range(32):
            controllerVM.fail(attach)

        self.assertEqual(controllerVM.succeed("virsh dumpxml testvm"), original_xml)

        # Fix the missing file without restarting the guest or virtchd.
        # The attachment must succeed and the guest must see the new device.
        controllerVM.succeed(f"qemu-img create -f raw {shlex.quote(disk_path)} 100M")
        hotplug(controllerVM, attach)

    def test_hotplug(self):
        """
        Tests device hot plugging with multiple devices of different types:
        - attaching a disk (persistent, cache=none)
        - attaching a network with type 'ethernet' (persistent)
        - attaching a network with type 'network' (transient)
        - attaching a network with type 'bridge' (transient)

        Also connects into the VM via each attached network interface.
        :return:
        """

        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        controllerVM.succeed("qemu-img create -f raw /tmp/disk.img 100M")

        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --persistent --source /tmp/disk.img --cache none --subdriver raw",
        )
        # Only the disk with cache=none must use direct I/O.
        infoJson = json.loads(
            controllerVM.succeed(
                "ch-remote --api-socket /run/libvirt/ch/testvm-socket info"
            )
        )
        disks = infoJson["config"]["disks"]
        self.assertTrue(
            any(disk["path"] == "/tmp/disk.img" and disk["direct"] for disk in disks),
            "the hotplugged disk should have direct=on",
        )
        self.assertTrue(
            all(
                not disk["direct"] for disk in disks if disk["path"] != "/tmp/disk.img"
            ),
            "none but the hotplugged disk should have direct=on",
        )

        hotplug(
            controllerVM,
            "virsh attach-device --persistent testvm /etc/new_interface.xml",
        )
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface_type_network.xml",
        )
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface_type_bridge.xml",
        )

        # Test attached network interface (type ethernet)
        wait_for_ssh(controllerVM, ip="192.168.2.2")
        # Test attached network interface (type network - managed by libvirt)
        wait_for_ssh(controllerVM, ip="192.168.3.2")
        # Test attached network interface (type bridge)
        wait_for_ssh(controllerVM, ip="192.168.4.2")

        hotplug(controllerVM, "virsh detach-disk --domain testvm --target vdb")
        hotplug(controllerVM, "virsh detach-device testvm /etc/new_interface.xml")
        hotplug(
            controllerVM,
            "virsh detach-device testvm /etc/new_interface_type_network.xml",
        )
        hotplug(
            controllerVM,
            "virsh detach-device testvm /etc/new_interface_type_bridge.xml",
        )

    def test_event_handler_teardown_on_virtchd_restart(self):
        """
        Restarting virtchd with an idle event handler must complete promptly,
        and the reattached handler must continue to deliver domain events.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        restart_virtchd(controllerVM)
        assert_domain_domstate(controllerVM, "running")

        with capture_libvirt_events(controllerVM) as events:
            controllerVM.succeed("virsh suspend testvm")
            assert_domain_domstate(controllerVM, "paused")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Suspended Paused",
            )

            controllerVM.succeed("virsh resume testvm")
            assert_domain_domstate(controllerVM, "running")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Resumed Unpaused",
            )

    def test_libvirt_restart(self):
        """
        We test the restart of the libvirt daemon. A restart requires that
        we correctly re-attach to persistent domain, which can currently be
        running or shutdown.
        Previously, shutdown domains were detected as running which led to
        problems when trying to interact with them. Thus, we check the restart
        with both running and shutdown domains.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        controllerVM.succeed("virsh shutdown testvm")
        controllerVM.wait_until_succeeds("virsh domstate testvm | grep 'shut off'")
        controllerVM.succeed("systemctl restart virtchd")

        controllerVM.succeed("virsh list --all | grep 'shut off'")

        controllerVM.succeed("virsh start testvm")
        controllerVM.succeed("systemctl restart virtchd")
        controllerVM.succeed("virsh list | grep 'running'")

        # Stopping a domain after a daemon restart must clean up its
        # pidfile: the path only lives in daemon memory and used to be
        # lost across the restart, leaking one pidfile per stopped
        # domain.
        controllerVM.succeed("virsh destroy testvm")
        controllerVM.fail("test -e /run/libvirt/ch/testvm.pid")

    def test_memory_prefault(self):
        """
        Test that immediate memory allocation is passed to Cloud Hypervisor as
        memory pre-faulting.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-prefault.xml")
        controllerVM.succeed("virsh start testvm")

        controllerVM.succeed(
            "ch-remote --api-socket /run/libvirt/ch/testvm-socket info | jq -e '.config.memory.prefault == true' > /dev/null"
        )

    def test_numa_topology(self):
        """
        We test that a NUMA topology and NUMA tunings are correctly passed to
        Cloud Hypervisor and the VM.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-numa.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        # Check that there are 2 NUMA nodes
        ssh(controllerVM, "ls /sys/devices/system/node/node0")

        ssh(controllerVM, "ls /sys/devices/system/node/node1")

        # Check that there are 2 CPU sockets and 2 threads per core
        out = ssh(controllerVM, "lscpu | grep Socket | awk '{print $2}'")
        self.assertEqual(int(out), 2, "could not find two sockets")

        out = ssh(controllerVM, "lscpu | grep Thread\\( | awk '{print $4}'")
        self.assertEqual(int(out), 2, "could not find two threads per core")

    def test_cirros_image(self):
        """
        The cirros image is often used as the most basic initial image to test
        via openstack or libvirt. We want to make sure it boots flawlessly.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-cirros.xml")
        controllerVM.succeed("virsh start testvm")

        # Attach a network where libvirt performs DHCP as the cirros image has
        # no static IP in it.
        # We can't use our hotplug() helper here, as it's network check would
        # fail at this point.
        controllerVM.succeed(
            "virsh attach-device testvm /etc/new_interface_type_network.xml"
        )
        # The VM boot takes very long (due to DHCP on the default interface
        # which doesn't uses DHCP.
        wait_for_ssh(
            controllerVM,
            user="cirros",
            password="gocubsgo",
            ip="192.168.3.42",
            # The VM boot is very slow as it tries to perform DHCP on all
            # interfaces.
            retries=350,
        )

    def test_save_restore_during_boot(self):
        """
        Test save and restore while the VM is in early boot.
        """
        save_file = "/tmp/testvm.save"

        controllerVM.succeed("virsh define /etc/domain-chv-serial-file.xml")
        controllerVM.succeed("virsh start testvm")

        time.sleep(1)

        # Trigger save while the guest is still in early boot.
        controllerVM.succeed(f"virsh save testvm {save_file}")
        controllerVM.succeed(f"virsh restore {save_file}")
        assert_domain_domstate(controllerVM, "running")
        wait_for_ssh(controllerVM)

    def test_serial_file_output(self):
        """
        Test that the serial to file configuration works.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-serial-file.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        status, out = controllerVM.execute("cat /tmp/vm_serial.log | wc -l")
        self.assertGreater(int(out), 50, "no serial log output")

        status, out = controllerVM.execute("grep 'Welcome to NixOS' /tmp/vm_serial.log")

    def test_pause_resume_during_boot(self):
        """
        Execute suspend/resume while the VM is still booting with
        multi-queue virtio block and network devices.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-virtio-multiqueue.xml")
        controllerVM.succeed("virsh start testvm")

        # Keep the guest in its early boot phase where the failure was
        # observed, but still give the VMM time to initialize the domain.
        time.sleep(3)

        controllerVM.succeed("virsh suspend testvm", timeout=15)
        assert_domain_domstate(controllerVM, "paused")

        controllerVM.succeed("virsh resume testvm", timeout=15)
        assert_domain_domstate(controllerVM, "running")
        wait_for_ssh(controllerVM, retries=200)

    def test_managedsave(self):
        """
        Test that the managedsave call results in a state file. Further, we
        ensure the transient xml definition of the domain is deleted correctly
        after the managedsave call, because this was an issue before.
        It is also tested if the restore call is able to restore the domain successfully.
        """

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        # Place some temporary file that would not survive a reboot in order to
        # check that we are indeed restored from the saved state.
        ssh(controllerVM, "touch /tmp/foo")

        controllerVM.succeed("virsh managedsave testvm")

        controllerVM.succeed("ls /var/lib/libvirt/ch/save/testvm.save/state.json")
        controllerVM.succeed("ls /var/lib/libvirt/ch/save/testvm.save/config.json")
        controllerVM.succeed("ls /var/lib/libvirt/ch/save/testvm.save/memory-ranges")
        controllerVM.succeed("ls /var/lib/libvirt/ch/save/testvm.save/libvirt-save.xml")

        controllerVM.fail("find /run/libvirt/ch -name *.xml | grep .")

        controllerVM.succeed("virsh restore /var/lib/libvirt/ch/save/testvm.save/")
        controllerVM.succeed("virsh managedsave-remove testvm")

        wait_for_ssh(controllerVM)

        ssh(controllerVM, "ls /tmp/foo")

    def test_managedsave_survives_virtchd_restart(self):
        """
        A daemon restart between managedsave and restore (e.g. a host
        update) must not lose the managed save: hasManagedSave only lives
        in memory and used to be forgotten, so a later start silently
        booted the domain fresh from its older disk state.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # Marker that only survives a restore, not a fresh boot.
        ssh(controllerVM, "touch /tmp/restore-marker")

        controllerVM.succeed("virsh managedsave testvm")
        controllerVM.succeed("systemctl restart virtchd")

        controllerVM.succeed("virsh start testvm")
        # A consumed save directory proves an actual restore.
        controllerVM.fail("ls /var/lib/libvirt/ch/save/testvm.save")

        wait_for_ssh(controllerVM)
        ssh(controllerVM, "ls /tmp/restore-marker")

    def test_shutdown(self):
        """
        Test that transient XMLs are cleaned up correctly when using different
        methods to shutdown the VM:
            * VM shuts down from the inside via "shutdown" command
            * virsh shutdown
            * virsh shutdown while the guest ignores the power button
            * virsh destroy
        """

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        def is_shutoff():
            return (
                controllerVM.execute('virsh domstate testvm | grep "shut off"')[0] == 0
            )

        with capture_libvirt_events(controllerVM) as events:
            # Do some extra magic to not end in a hanging SSH session if the
            # shutdown happens too fast.
            ssh(
                controllerVM,
                "nohup sh -c 'sleep 5 && shutdown now' >/dev/null 2>&1 &",
            )

            wait_until_succeed(is_shutoff, ctx="testvm shut off")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Shutdown Finished after guest request",
            )
            events.assert_no_event(
                "event 'lifecycle' for domain 'testvm': Shutdown Finished after host request",
            )

            controllerVM.fail("find /run/libvirt/ch -name *.xml | grep .")

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        with capture_libvirt_events(controllerVM) as events:
            controllerVM.succeed("virsh shutdown testvm")
            wait_until_succeed(is_shutoff, ctx="testvm shut off")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Shutdown Finished after host request",
            )
            events.assert_no_event(
                "event 'lifecycle' for domain 'testvm': Shutdown Finished after guest request",
            )

            controllerVM.fail("find /run/libvirt/ch -name *.xml | grep .")

        # Ensure VM is shut off, by failing to ssh into it.
        with self.assertRaises(RuntimeError):
            ssh(controllerVM, "true")

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # Ensure the next power button event is ignored.
        ssh(controllerVM, "mkdir -p /run/systemd/logind.conf.d")
        content = "[Login]\nHandlePowerKey=ignore\n"
        ssh(
            controllerVM,
            f"printf '{content}' > /run/systemd/logind.conf.d/ignore-power-key.conf",
        )
        ssh(controllerVM, "systemctl restart systemd-logind")

        with capture_libvirt_events(controllerVM) as events:
            controllerVM.succeed("virsh shutdown testvm")
            time.sleep(5)

            assert_domain_domstate(controllerVM, "running")
            ssh(controllerVM, "true")
            events.assert_no_event(
                "event 'lifecycle' for domain 'testvm': Shutdown",
            )

        with capture_libvirt_events(controllerVM) as events:
            controllerVM.succeed("virsh destroy testvm")
            wait_until_succeed(is_shutoff, ctx="testvm shut off")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Stopped Destroyed",
            )
            events.assert_no_event(
                "event 'lifecycle' for domain 'testvm': Shutdown",
            )

            controllerVM.fail("find /run/libvirt/ch -name *.xml | grep .")

    def test_libvirt_event_stop_failed(self):
        """
        Test that a Stopped Failed event is emitted in case the Cloud
        Hypervisor process crashes.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        with capture_libvirt_events(controllerVM) as events:
            # Simulate crash of the VMM process.
            controllerVM.succeed("kill -9 $(pidof cloud-hypervisor)")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Stopped Failed",
            )

        # In case we would not detect the crash, Libvirt would still show the
        # domain as running.
        controllerVM.succeed('virsh list --all | grep "shut off"')

        # Check that this case of shutting down a domain also leads to the
        # cleanup of the transient XML correctly.
        controllerVM.fail("find /run/libvirt/ch -name *.xml | grep .")

    def test_serial_tcp(self):
        """
        Test that the TCP serial mode of Cloud Hypervisor works when defined
        via Libvirt. Further, the test checks that simultaneous logging to file
        works.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-serial-tcp.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        # Check that port 2222 is used by cloud hypervisor
        controllerVM.succeed(
            "ss --numeric --processes --listening --tcp src :2222 | grep cloud-hyperviso"
        )

        # Check that we log to file in addition to the TCP socket
        def prompt():
            status, _ = controllerVM.execute(
                "grep -q 'Welcome to NixOS' /tmp/vm_serial.log"
            )
            return status == 0

        wait_until_succeed(prompt, ctx="NixOS welcome in serial log file")

        controllerVM.succeed(
            textwrap.dedent("""
            cat > /tmp/socat.expect << EOF
            spawn socat - TCP:localhost:2222
            send "\\n\\n"
            expect "$"
            send "pwd\\n"
            expect {
            -exact "/home/nixos" { }
            timeout { puts "timeout hitted!"; exit 1}
            }
            send \\x03
            expect eof
            EOF
        """).strip()
        )

        # The expect script tests interactivity of the serial connection by
        # executing 'pwd' and checking a proper response output
        controllerVM.succeed("expect /tmp/socat.expect")

    def test_virsh_console_works_with_pty(self):
        """
        The test checks that a 'virsh console' command results in an
        interactive console session were we are able to interact with the VM.
        This is done with a PTY configured as a serial backend.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-serial-pty.xml")
        controllerVM.succeed("virsh start testvm")

        controllerVM.succeed(
            textwrap.dedent("""
            cat > /tmp/console.expect << EOF
            spawn virsh console testvm
            send "\\n\\n"
            sleep 1
            expect "$"
            send "pwd\\n"
            expect {
                -exact "/home/nixos" { }
                timeout { puts "timeout hitted!"; exit 1}
            }
            send \\x1d
            expect eof
            EOF
        """).strip()
        )

        wait_for_ssh(controllerVM)

        controllerVM.succeed("expect /tmp/console.expect")

    def test_ch_endpoint_network_announcements(self):
        """
        Tests the network announcements endpoint, typically invoked after a
        migration by the management layer.
        """

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        # The downstream API endpoint is not (yet) available in ch-remote,
        # so we use curl:
        send_announcement_cmd = [
            "curl",
            "--fail-with-body",
            "--http1.1",
            "--unix-socket",
            "/run/libvirt/ch/testvm-socket",
            "-X",
            "PUT",
            "-H",
            "Accept: application/json",
            "http://localhost/api/v1/vm.post-migration-announce",
        ]
        send_announcement_cmd = shlex.join(send_announcement_cmd)

        def capture_and_check(net_devices: int):
            """
            On each invocation, check the number of distinct source MACs
            seen in RARP and GARP packets.
            """
            print(f"Testing with {net_devices} devices")
            rounds = 3
            for _ in range(rounds):
                start_net_capture(controllerVM)
                controllerVM.succeed(send_announcement_cmd)
                stop_net_capture_and_assert_migration_announcements(
                    controllerVM, expected_announcements=net_devices
                )

        capture_and_check(1)

        # We now hotplugged a NIC: next we expect two announcements per invocation
        hotplug(
            controllerVM,
            "virsh attach-device --persistent testvm /etc/new_interface.xml",
        )
        wait_for_ssh(controllerVM, ip="192.168.2.2")

        capture_and_check(2)

    def test_disk_resize_raw(self):
        """
        Test disk resizing for RAW images during VM runtime.

        Here we test that we can grow and shrink a RAW image. Further, we test
        that both size modes (KiB and Byte) are working correctly.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        disk_size_bytes_10M = 1024 * 1024 * 10
        disk_size_bytes_100M = 1024 * 1024 * 100
        disk_size_bytes_200M = 1024 * 1024 * 200

        wait_for_ssh(controllerVM)

        controllerVM.succeed("qemu-img create -f raw /tmp/disk.img 100M")
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --persistent --source /tmp/disk.img --subdriver raw",
        )
        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )
        disk_size_host = controllerVM.succeed("ls /tmp/disk.img -l | awk '{print $5}'")

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_100M, "guest disk size should match"
        )
        self.assertEqual(
            int(disk_size_host), disk_size_bytes_100M, "host disk size should match"
        )

        # Use full file path instead of virtual device name here because both should work with --path
        controllerVM.succeed(
            f"virsh blockresize --domain testvm --path /tmp/disk.img --size {disk_size_bytes_10M // 1024}"
        )

        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )
        disk_size_host = controllerVM.succeed("ls /tmp/disk.img -l | awk '{print $5}'")

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_10M, "guest disk size should match"
        )
        self.assertEqual(
            int(disk_size_host), disk_size_bytes_10M, "host disk size should match"
        )

        # Use virtual device name as --path
        controllerVM.succeed(
            f"virsh blockresize --domain testvm --path vdb --size {disk_size_bytes_200M // 1024}"
        )

        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )
        disk_size_host = controllerVM.succeed("ls /tmp/disk.img -l | awk '{print $5}'")

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_200M, "guest disk size should match"
        )
        self.assertEqual(
            int(disk_size_host), disk_size_bytes_200M, "host disk size should match"
        )

        # Use bytes instead of KiB
        controllerVM.succeed(
            f"virsh blockresize --domain testvm --path vdb --size {disk_size_bytes_100M}b"
        )

        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )
        disk_size_host = controllerVM.succeed("ls /tmp/disk.img -l | awk '{print $5}'")

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_100M, "guest disk size should match"
        )
        self.assertEqual(
            int(disk_size_host), disk_size_bytes_100M, "host disk size should match"
        )

        # Changing to capacity must fail and not change the disk size because it
        # is not supported for file-based disk images.
        controllerVM.fail("virsh blockresize --domain testvm --path vdb --capacity")

        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )
        disk_size_host = controllerVM.succeed("ls /tmp/disk.img -l | awk '{print $5}'")

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_100M, "guest disk size should match"
        )
        self.assertEqual(
            int(disk_size_host), disk_size_bytes_100M, "host disk size should match"
        )

    def test_disk_is_locked(self):
        """
        Test that Cloud Hypervisor indeed locks images using advisory OFD locks.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        controllerVM.succeed("qemu-img create -f raw /tmp/disk.img 100M")

        # Check that the disk isn't locked yet.
        # Grepping only for "cloud-hyperviso OFDLCK", since `lslocks` truncates the output.
        # We expect `grep` to fail since the file isn't locked yet.
        controllerVM.fail(
            "lslocks --bytes --notruncate -o COMMAND,TYPE,MODE,M,START,END,PATH | grep 'cloud-hyperviso OFDLCK'"
        )

        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /tmp/disk.img --mode readonly --subdriver raw",
        )

        # Check for shared read lock
        out = controllerVM.succeed(
            "lslocks --bytes --notruncate -o COMMAND,TYPE,MODE,M,START,END,PATH | grep 'cloud-hyperviso OFDLCK'"
        )
        self.assertIn("cloud-hyperviso OFDLCK READ  0   100 100 /tmp/disk.img", out)
        self.assertIn("cloud-hyperviso OFDLCK READ  0   201 201 /tmp/disk.img", out)
        self.assertEqual(len(out.splitlines()), 2, "expected exactly 2 lines")

        hotplug(controllerVM, "virsh detach-disk --domain testvm --target vdb")

        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /tmp/disk.img --subdriver raw",
        )

        # Check for exclusive write lock
        out = controllerVM.succeed(
            "lslocks --bytes --notruncate -o COMMAND,TYPE,MODE,M,START,END,PATH | grep 'cloud-hyperviso OFDLCK'"
        )
        self.assertIn("cloud-hyperviso OFDLCK READ  0   100 101 /tmp/disk.img", out)
        self.assertIn("cloud-hyperviso OFDLCK READ  0   103 103 /tmp/disk.img", out)
        self.assertIn("cloud-hyperviso OFDLCK READ  0   201 201 /tmp/disk.img", out)
        self.assertIn("cloud-hyperviso OFDLCK READ  0   203 203 /tmp/disk.img", out)
        self.assertEqual(len(out.splitlines()), 4, "expected exactly 4 lines")

        hotplug(controllerVM, "virsh detach-disk --domain testvm --target vdb")

    def test_disk_resize_qcow2(self):
        """
        Test disk resizing for qcow2 images during VM runtime.

        We expect that resizing the image fails because CHV does
        not have support for qcow2 resizing yet.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        disk_size_bytes_10M = 1024 * 1024 * 10
        disk_size_bytes_100M = 1024 * 1024 * 100

        wait_for_ssh(controllerVM)

        controllerVM.succeed("qemu-img create -f qcow2 /tmp/disk.img 100M")
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --persistent --source /tmp/disk.img --subdriver qcow2",
        )
        disk_size_guest = ssh(
            controllerVM, "lsblk --raw -b /dev/vdb | awk '{print $4}' | tail -n1"
        )

        self.assertEqual(
            int(disk_size_guest), disk_size_bytes_100M, "guest disk size should match"
        )

        controllerVM.fail(
            f"virsh blockresize --domain testvm --path vdb --size {disk_size_bytes_10M // 1024}"
        )

    def test_bdfs_implicitly_assigned_same_after_recreate(self):
        """
        Test that BDFs stay consistent after a recreate when hotplugging
        a transient and then a persistent device.

        The persistent config needs to adopt the assigned BDF correctly
        to recreate the same device at the same address after recreate.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        # Add a persistent network device, i.e. the device should re-appear
        # when the VM is destroyed and recreated.
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdb.img 5M"
        )
        # Attach to implicit BDF 0:04.0, transient
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /var/lib/libvirt/storage-pools/nfs-share/vdb.img --subdriver raw",
        )
        # Attach to implicit BDF 0:05.0, persistent
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface.xml --persistent",
        )
        # The net device was attached persistently, so we expect the device to be there after a recreate, but not the
        # disk. We indeed expect it to be not there anymore and leave a hole in the assigned BDFs
        devices_before = pci_devices_by_bdf(controllerVM)
        del devices_before[PciBdf(domain=0x0, bus=0x0, device=0x4, function=0x0)]

        # Transiently detach the devices. Net should re-appear when the VM is recreated.

        hotplug(controllerVM, "virsh detach-device testvm /etc/new_interface.xml")
        hotplug(controllerVM, "virsh detach-disk --domain testvm --target vdb")

        controllerVM.succeed("virsh destroy testvm")

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        devices_after = pci_devices_by_bdf(controllerVM)
        self.assertEqual(
            devices_after,
            devices_before,
            "devices should match after detach and restart",
        )

    def test_bdf_domain_defs_in_sync_after_transient_unplug(self):
        """
        Test that BDFs that are handed out persistently are not freed by
        transient unplugs.

        The persistent domain definition (XML) needs to adopt the assigned BDF
        correctly and when unplugging a device, the transient domain definition
        has to respect BDFs that are already reserved in the persistent domain
        definition. In other words, we test that BDFs are correctly synced
        between persistent and transient domain definition whenever both are
        affected and that weird hot/-unplugging doesn't make both domain
        definitions go out of sync.

        Developer note: This test assumes that BDFs are handed out with the
        first free numerical smallest BDF first and that freed BDFs can be
        reused. Currently this is enforced by test
        `test_bdf_implicit_assignment`. Without these constraints, this test
        will not be able to detect a conflict. E.g. without BDFs being reused
        and handing out BDFs in a round robin approach, could lead to some kind
        of wrapping, that hands out the correct BDF by accident and doesn't
        provoke the conflict we are checking for.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # Add a persistent disk. Note: If we would add a network device with <target dev = "vnet*">, then this test
        # would fail. This is because libvirt uses "vnet*" as one of its prefixes for auto-generated names and
        # clears any occurrence of such names from the config.
        devices_persistent = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdb.img 5M"
        )
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /var/lib/libvirt/storage-pools/nfs-share/vdb.img --persistent --subdriver raw",
        )
        # Check that vdb is added to the same PCI slot in both definitions
        devices_persistent_vdb_added = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        devices_transient = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        new_bdf_vdb = list(
            (set(devices_persistent_vdb_added.keys())).difference(
                set(devices_persistent.keys())
            )
        )[0]
        self.assertEqual(
            devices_persistent_vdb_added.get(new_bdf_vdb),
            devices_transient.get(new_bdf_vdb),
            f"device at BDF {new_bdf_vdb} should match in transient and persistent config",
        )
        # Remove transient. The device is removed from the transient domain definition but not from the persistent
        # one. The transient domain definition has to mark the BDF as still in use nevertheless.
        hotplug(controllerVM, "virsh detach-disk --domain testvm --target vdb")
        devices_transient = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        self.assertIsNone(
            devices_transient.get(new_bdf_vdb),
            f"no device should exist at BDF {new_bdf_vdb}",
        )
        # Attach another device persistently. If we did not respect in the transient domain definition that the disk
        # we detached before is still present in persistent domain definition, then we now try to assign
        # `new_bdf_vdb` twice in the persistent domain definition. In other words: Persistent and transient domain
        # definition's BDF management are out of sync if this command fails.
        # Developer note: This assumption only holds as long as we hand out the first free BDF that is numerical the
        # smallest and as long as the algorithm clear BDF for reuse. See the developer node in the documentation
        # string of this test.
        hotplug(
            controllerVM,
            "virsh attach-device testvm /etc/new_interface.xml --persistent",
        )
        # Find the new devices and their BDFs by comparing to older state
        devices_persistent = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        bdf_new_devices = list(
            (set(devices_persistent.keys())).difference(
                set(devices_persistent_vdb_added.keys())
            )
        )
        # Ensure the same device can be found with the same BDF in the transient definition
        devices_transient = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        for bdf in bdf_new_devices:
            self.assertEqual(
                devices_transient.get(bdf),
                devices_persistent.get(bdf),
                "devices should match in transient and persistent config",
            )

    def test_bdf_domain_defs_in_sync_after_transient_hotplug(self):
        """
        Test that BDFs that are handed out persistently are not freed by
        transient unplugs.

        The persistent config needs to adopt the assigned BDF correctly
        and when unplugging a device, the transient config has to
        respect BDFs that are already reserved in the persistent config.
        In other words, we test that BDFs are correctly synced between
        persistent and transient config whenever both are affected and
        that weird hot/-unplugging doesn't make both configs go out of
        sync.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # Add a transient disk.
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdb.img 5M"
        )
        devices_transient_before = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /var/lib/libvirt/storage-pools/nfs-share/vdb.img --subdriver raw",
        )
        # Following the expected semantics, we now have a disk device in the transient definition that is missing in
        # the persistent one. We need to find its BDF in the transient definition and check that there is no match
        # in the persistent one.
        devices_persistent = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        devices_transient_now = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        new_bdf_transient = list(
            (set(devices_transient_now.keys())).difference(
                set(devices_transient_before.keys())
            )
        )[0]
        self.assertIsNone(
            devices_persistent.get(new_bdf_transient),
            f"no device should exist at BDF {new_bdf_transient}",
        )

        # Attach another device persistently. If we did not respect in the persistent definition that the disk we
        # attached before is still present in transient definition, then we now try to assign the BDF of the disk
        # attached transiently before to the new network interface. In other words: Persistent and transient
        # config's BDF management are out of sync. We can see the result by looking into the domain definition...
        hotplug(
            controllerVM,
            "virsh attach-interface --target l33t_n37 --persistent --type network --source libvirt-testnetwork --mac DE:AD:BE:EF:13:37 --model virtio testvm",
        )
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdc.img 5M"
        )
        hotplug(
            controllerVM,
            "virsh attach-disk --domain testvm --persistent --target vdc --source /var/lib/libvirt/storage-pools/nfs-share/vdc.img --subdriver raw",
        )

        # So now look into the config
        devices_persistent_end = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        devices_transient_end = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        # Find the BDFs of devices we just added
        bdf_new_devices = list(
            (set(devices_transient_end.keys())).difference(
                set(devices_transient_now.keys())
            )
        )
        # And make sure that the exact same devices share the same BDF in transient and persistent definitions
        for bdf in bdf_new_devices:
            self.assertEqual(
                devices_transient_end.get(bdf),
                devices_persistent_end.get(bdf),
                "devices should match in transient and persistent config",
            )

    def test_libvirt_default_net_prefix_triggers_desynchronizing(self):
        """
        Test that using a libvirt reserved name for a net device leads to asynchronism between domain definitions.

        We sync BDFs by finding the net device under its `ifname` property. `ifname` is cleared if the device definition
        uses a prefix that is reserved by libvirt. This test ensure that clearing works and warns us about semantic
        changes in libvirt's parsing infrastructure if it fails.
        """
        # Using define + start creates a "persistent" domain rather than a transient
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)
        # We need to know all devices after starting the VM to conclude which one is new later
        devices_before_attach = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        # Add network interface that uses a libvirt reserved prefix as argument for `target`. We expect it to be
        # cleared which leads to address synchronization failing.
        hotplug(
            controllerVM,
            "virsh attach-interface --target vnet2 --persistent --type network --source libvirt-testnetwork --mac DE:AD:BE:EF:13:37 --model virtio testvm",
        )
        devices_persistent = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_PERSISTENT_PATH
        )
        devices_transient = parse_devices_from_dom_def(
            controllerVM, DOMAIN_DEF_TRANSIENT_PATH
        )
        bdf_in_transient = list(
            (set(devices_transient.keys())).difference(
                set(devices_before_attach.keys())
            )
        )[0]
        # By chance the net device receives the same BDF in both domain definitions, so look for an exact match. If
        # we find one, this means definitions are in sync (because even the `target` attribute is right)
        if devices_persistent[bdf_in_transient] is not None:
            self.assertNotEqual(
                devices_transient.get(bdf_in_transient),
                devices_persistent.get(bdf_in_transient),
            )

    def test_bdf_invalid_device_id(self):
        """
        Test that a BDF with invalid device ID generates an error in libvirt.

        We test the case that a device id higher than 31 is used by a device.
        """
        # Create a VM
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # We need to check that no devices are added, so let's save how
        # many devices are present in the VM after creating it.
        num_before_expected_failure = number_of_devices(controllerVM)
        # Add a persistent disk.
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdb.img 5M"
        )
        # Now we create a disk that we hotplug to a BDF with a device
        # ID 32. This should fail.
        hotplug_fail(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /var/lib/libvirt/storage-pools/nfs-share/vdb.img --persistent --address pci:0.0.20.0 --subdriver raw",
        )
        wait_for_guest_pci_device_enumeration(controllerVM, num_before_expected_failure)

    def test_bdf_valid_device_id_with_function_id(self):
        """
        Test that a BDFs containing a function ID leads to errors.

        CHV currently doesn't support multi function devices. So we need
        to checks that libvirt does not allow to attach such devices. We
        check that instantiating a domain with function ID doesn't work.
        Then we test that we cannot hotplug a device with a function ID
        in its BDF definition.
        """
        # We don't support multi function devices currently. The config
        # below defines a device with function ID, so instantiating it
        # should fail.
        controllerVM.fail("virsh define /etc/domain-chv-static-bdf-with-function.xml")

        # Now create a VM from a definition that does not contain any
        # function IDs in it device definition.
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        # We need to check that no devices are added, so let's save how
        # many devices are present in the VM after creating it.
        num_before_expected_failure = number_of_devices(controllerVM)
        # Now we create a disk that we hotplug to a BDF with a function
        # ID. This should fail.
        controllerVM.succeed(
            "qemu-img create -f raw /var/lib/libvirt/storage-pools/nfs-share/vdb.img 5M"
        )
        hotplug_fail(
            controllerVM,
            "virsh attach-disk --domain testvm --target vdb --source /var/lib/libvirt/storage-pools/nfs-share/vdb.img --persistent --address pci:0.0.1f.5 --subdriver raw",
        )
        # Even though we only land here if the command above failed, we
        # should still ensure that no new devices magically appeared.
        wait_for_guest_pci_device_enumeration(controllerVM, num_before_expected_failure)

    def test_list_cpu_models(self):
        """
        This tests checks that the cpu-models API call is implemented and
        returns at least a cascade-lake and a sapphire-rapids model.
        Further, we check that the domain capabilities API call returns the
        expected CPU profile as usable.
        Both is required to be able to use the specific CPU profile.
        While the 'virsh cpu-models' call only lists the CPU profiles the VMM
        supports, the 'virsh domcapabilities' call takes into account the hosts
        architecture. Thus, the latter reports what CPU profile actually can be
        used in the current environment.
        """
        expected_cpu_models = [
            "cascade-lake",
            "sapphire-rapids",
        ]

        cpu_models_out = controllerVM.succeed("virsh cpu-models x86_64")
        domcapabilities_out = controllerVM.succeed("virsh domcapabilities")

        for model in expected_cpu_models:
            self.assertIn(model, cpu_models_out, "should report supported CPU model")
            self.assertIn(
                f"<model usable='yes' vendor='Intel' canonical='{model}'>{model}</model>",
                domcapabilities_out,
                "should report supported CPU model",
            )

    def test_list_smbios_biosinfo(self):
        """
        This test checks the SMBIOS BIOS Information fields `vendor` and
        `version`. These are provided by Cloud Hypervisor and should be
        present without any SMBIOS overrides.
        """
        expected_field_values = {
            "bios-vendor": "cloud-hypervisor",
            "bios-version": "0",
        }

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        for dmi_string, expected in expected_field_values.items():
            actual = ssh(
                controllerVM,
                f"dmidecode --string {dmi_string} | tr -d '\\n'",
            )
            self.assertEqual(expected, actual, "smbios biosinfo should match")

    def test_list_smbios_sysinfo(self):
        """
        This test checks the SMBIOS System Information fields
        `manufacturer`, `product name`, `version`, `serial number`, `uuid`,
        `sku number`, `family`, and the `chassis asset` field.
        These are overwritten using the specified libvirt XML configuration,
        so the default values `Cloud Hypervisor` and `cloud-hypervisor`
        should not appear.
        """
        expected_field_values = {
            "system-manufacturer": "My Manufacturer",
            "system-product-name": "My ProductName",
            "system-version": "123456",
            "system-serial-number": "123-123-123",
            "system-uuid": "4eb6319a-4302-4407-9a56-802fc7e6a422",
            "system-sku-number": "SKU-SKU-SKU",
            "system-family": "My Family",
            "chassis-asset-tag": "My AssetTag",
        }

        controllerVM.succeed("virsh define /etc/domain-chv-smbios.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        for dmi_string, expected in expected_field_values.items():
            actual = ssh(
                controllerVM,
                f"dmidecode --string {dmi_string} | tr -d '\\n'",
            )
            self.assertEqual(expected, actual, "smbios sysinfo should match")

        actual = ssh(
            controllerVM,
            "cat /sys/devices/virtual/dmi/id/chassis_asset_tag | tr -d '\\n'",
        )
        self.assertEqual(
            expected_field_values["chassis-asset-tag"],
            actual,
            "smbios chassis should match",
        )

    def test_list_smbios_host(self):
        """
        This test checks the SMBIOS System Information fields
        `manufacturer`, `product name`, `version`, `serial number`,
        `sku number`, `family` field.
        These are propagated from the host, in this case from the QEMU VM.
        One exception is the field `uuid` which is not propagated by libvirt
        when the smbios mode is set to `host`.
        We read the values from the host and validate them against the
        CH guest.
        """
        expected_field_values = {}
        for dmi_string in [
            "system-manufacturer",
            "system-product-name",
            "system-version",
            "system-serial-number",
            "system-sku-number",
            "system-family",
        ]:
            expected_field_values[dmi_string] = controllerVM.succeed(
                f"dmidecode -s {dmi_string} | tr -d '\\n'",
            )

        controllerVM.succeed("virsh define /etc/domain-chv-smbios-host.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        for dmi_string, expected in expected_field_values.items():
            actual = ssh(
                controllerVM,
                f"dmidecode --string {dmi_string} | tr -d '\\n'",
            )
            self.assertEqual(expected, actual, "smbios string should match")

    def test_list_smbios_oem_strings(self):
        """
        This test checks the SMBIOS OEM Strings (Type 11) entries.
        These are overwritten using the specified libvirt XML configuration.
        """
        expected_oem_strings = [
            "oem-7f3d9b23",
            "oem-2c8a1e6f",
            "oem-91d4c0aa",
        ]

        controllerVM.succeed("virsh define /etc/domain-chv-smbios-oem.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        oem_strings_out = ssh(controllerVM, "dmidecode -t 11 --quiet")
        for expected in expected_oem_strings:
            self.assertIn(expected, oem_strings_out, "should have smbios OEM string")

    def test_suspend_resume(self):
        """
        Tests suspend and resume.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-numa.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        with capture_libvirt_events(controllerVM) as events:
            controllerVM.succeed("virsh suspend testvm")
            assert_domain_domstate(controllerVM, "paused")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Suspended Paused",
            )

            controllerVM.succeed("virsh resume testvm")
            assert_domain_domstate(controllerVM, "running")
            events.wait_for_event(
                "event 'lifecycle' for domain 'testvm': Resumed Unpaused",
            )

            wait_for_ssh(controllerVM)

    def test_reboot_guestinduced(self):
        """
        Performs a guest-induced VM reboot and checks the CPU pinning (affinity)
        is set properly at all stages.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-numa.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        vcpu_affinity_checks(self, controllerVM, context="before guest-induced reboot")

        try:
            ssh(controllerVM, "reboot now")
        except RuntimeError:
            # Reboots may happen so fast that the SSH session never properly
            # returns.
            pass

        # Check VM is actually rebooting
        wait_until_succeed(
            lambda: vm_unresponsive(controllerVM),
            retries=20,
            ctx="guest unresponsive (reboot)",
        )

        # Wait for reboot to finish
        wait_for_ssh(controllerVM)
        vcpu_affinity_checks(self, controllerVM, context="after guest-induced reboot")

    def test_reboot_externallytriggered(self):
        """
        Performs an externally triggered VM reboot and checks the CPU pinning
        (affinity) is set properly at all stages.
        """

        controllerVM.succeed("virsh define /etc/domain-chv-numa.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        vcpu_affinity_checks(
            self, controllerVM, context="before externally-triggered guest reboot"
        )

        controllerVM.succeed("virsh reboot testvm")

        # Check VM is actually rebooting
        wait_until_succeed(
            lambda: vm_unresponsive(controllerVM),
            retries=20,
            ctx="guest unresponsive (reboot)",
        )

        # Wait for reboot to finish
        wait_for_ssh(controllerVM)
        vcpu_affinity_checks(
            self, controllerVM, context="after externally-triggered guest reboot"
        )

    def test_reboot_during_write(self):
        """
        Tests filesystem consistency after a graceful shutdown during a write.

        Shutting down and restarting the domain must not corrupt the filesystem
        or remove the partially written file.
        """

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("qemu-img create -f raw /tmp/test-disk.img 2G")
        controllerVM.succeed(
            "virsh attach-disk --domain testvm --target vdb --persistent "
            "--source /tmp/test-disk.img --subdriver raw"
        )

        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        ssh(controllerVM, "mkfs.ext4 -F /dev/vdb")
        ssh(controllerVM, "mount /dev/vdb /mnt")

        ssh(
            controllerVM,
            "screen -dmS long-write dd if=/dev/urandom of=/mnt/test bs=1M count=1000",
        )
        # Wait until dd has written data and is still running.
        ssh(
            controllerVM,
            "until test -s /mnt/test && pgrep -x dd >/dev/null; do sleep 0.1; done",
        )

        controllerVM.succeed("virsh shutdown testvm")
        controllerVM.wait_until_succeeds("virsh domstate testvm | grep 'shut off'")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        print("fsck.ext4 -fy /dev/vdb:")
        print(ssh(controllerVM, "fsck.ext4 -fy /dev/vdb"))

        ssh(controllerVM, "mount /dev/vdb /mnt")
        print("ls -lh /mnt/test:")
        print(ssh(controllerVM, "ls -lh /mnt/test"))

    def test_nested_chv_guest(self):
        """
        Test that we are able to boot a nested CHV VM using a Cirros image.
        """

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)
        setup_nested_cirros(controllerVM)
        assert_nested_cirros_connectivity(controllerVM)

    def test_domain_with_many_devices_without_explicit_bdf(self):
        """
        We ran into an segfault when defining a domain that has a lot of
        devices defined in the initial domain XML. The segfault came because
        the queue where we collected the devices needed to be increased in
        size, and we resized it not enough (we used g_realloc with new element
        count, and not required bytes as expected).

        This test checks that defining and starting a domain that has a lot of
        initial devices defined works as expected.

        To be able to create a domain XML with a lot of devices defined, we
            1. start a working domain
            2. hotplug multiple disk devices
            3. shutdown the domain
            4. copy the persistent XML and strip the PCI addresses from it
            5. define a new domain from that XML
        """
        INITIAL_DISK_DEVICE_COUNT = 20

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        for i in range(1, INITIAL_DISK_DEVICE_COUNT + 1):
            controllerVM.succeed(f"qemu-img create -f raw /tmp/disk{i}.img 1M")
            hotplug(
                controllerVM,
                f"virsh attach-disk --domain testvm --target vd{string.ascii_lowercase[i]} --persistent --source /tmp/disk{i}.img --subdriver raw",
            )

        controllerVM.succeed("cp /var/lib/libvirt/ch/testvm.xml /tmp/domain.xml")
        controllerVM.succeed("sed -i '/<address/d' /tmp/domain.xml")
        controllerVM.succeed("virsh destroy testvm")
        controllerVM.succeed("virsh undefine testvm")

        controllerVM.succeed("virsh define /tmp/domain.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

    def test_add_remove_add_net_dev(self):
        """
        Test that we can add a network device (net_1), remove the originally present
        network device (net_0), then add another network device (net_2).
        Libvirt should provide network device ids to cloud-hypervisor without collision.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        wait_for_ssh(controllerVM)

        hotplug(controllerVM, "virsh attach-device testvm /etc/new_interface.xml")
        wait_for_ssh(controllerVM, ip="192.168.2.2")

        controllerVM.succeed("virsh detach-device testvm /etc/initial_interface.xml")
        wait_for_ssh(controllerVM, ip="192.168.2.2")

        controllerVM.succeed(
            "virsh attach-device testvm /etc/new_interface_type_network.xml"
        )
        wait_for_ssh(controllerVM, ip="192.168.2.2")

    def test_boot_not_enough_memory_16MiB(self):
        """
        This test replicates a scenario that we hit in production. We boot a VM
        with only 16MiB of memory, which is not even enough for the firmware (OVMF)
        to successfully boot. We expect that cloud-hypervisor survives such a
        scenario.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-cirros-16MiB-memory.xml")
        controllerVM.succeed("virsh start testvm")

        # Allow the firmware to run before checking that the VMM is still alive.
        time.sleep(5)
        controllerVM.succeed("pidof cloud-hypervisor")

        controllerVM.succeed("virsh destroy testvm")

    def test_boot_not_enough_memory_32MiB(self):
        """
        Boot a VM with only 32MiB of memory and check that Cloud Hypervisor
        survives, as in the 16MiB test. Using 32MiB of memory triggers a different code path in EDK2.
        """
        controllerVM.succeed("virsh define /etc/domain-chv-cirros-32MiB-memory.xml")
        controllerVM.succeed("virsh start testvm")

        # Allow the firmware to run before checking that the VMM is still alive.
        time.sleep(5)
        controllerVM.succeed("pidof cloud-hypervisor")

        controllerVM.succeed("virsh destroy testvm")

    def test_boot_triple_fault(self):
        """
        Trigger a triple fault using the guest's Linux reboot method and check
        that Cloud Hypervisor and libvirt survive and the guest boots again.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        boot_id = ssh(controllerVM, "cat /proc/sys/kernel/random/boot_id").strip()
        ssh(controllerVM, "echo triple > /sys/kernel/reboot/type")

        try:
            ssh(controllerVM, "systemctl reboot")
        except RuntimeError:
            # The reboot may close the SSH connection before it returns.
            pass

        controllerVM.wait_until_succeeds(
            "grep -qF 'Guest likely triple-faulted' /var/log/libvirt/ch/testvm.log", 60
        )
        controllerVM.succeed("pidof cloud-hypervisor")

        wait_for_ssh(controllerVM)
        self.assertNotEqual(
            ssh(controllerVM, "cat /proc/sys/kernel/random/boot_id").strip(),
            boot_id,
            "The guest should have rebooted after the triple fault",
        )

    def test_configured_queues_exceed_253(self):
        """
        We test that exceeding the Linux kernel limit of 253 file descriptors
        when sending them via SCM_RIGHTS mechanism results in a explicit error
        message.
        To hit the limit, we increase the number of virtio queues for the network device.
        """

        controllerVM.succeed(
            "virsh define /etc/domain-chv-virtio-multiqueue-high-queue-count.xml"
        )
        controllerVM.fail("virsh start testvm")

        controllerVM.wait_until_succeeds(
            "grep -qF 'Cannot send 254 file descriptors to Cloud Hypervisor' /var/log/libvirt/libvirtd.log",
            20,
        )

        # This start fails after the VMM process was already spawned. The
        # failure cleanup must not leak it as an unmanaged orphan.
        controllerVM.wait_until_fails("pidof cloud-hypervisor", timeout=30)

    def test_log_format(self):
        """
        Test that Cloud Hypervisor uses the expected log format.
        """
        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")

        # The regex matches the expected timestamp and line number values.
        controllerVM.wait_until_succeeds(
            r"grep -Eq 'cloud-hypervisor: [0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]+Z: <main> INFO:cloud-hypervisor/src/main\.rs:[0-9]+ -- v[^ ]+ starting' "
            r"/var/log/libvirt/ch/testvm.log",
            60,
        )

    def test_disk_multi_queue(self):
        """
        Test that multi-queue and other virtio-blk driver options for disks
        are supported.

        Hotplugs one disk per cache mode and checks that Cloud Hypervisor
        uses direct I/O exactly for the modes that
        virCHDiskCacheToDirectFlag() maps to it.
        """
        # Target device, cache mode (None: libvirt default), and whether
        # Cloud Hypervisor should use direct I/O.
        DISKS = [
            ("vdb", "directsync", True),
            ("vdc", "none", True),
            ("vdd", None, False),
        ]

        controllerVM.succeed("virsh define /etc/domain-chv.xml")
        controllerVM.succeed("virsh start testvm")
        wait_for_ssh(controllerVM)

        try:
            for dev, cache, _ in DISKS:
                cache_attr = f" cache='{cache}'" if cache else ""
                controllerVM.succeed(f"qemu-img create -f raw /tmp/{dev}.img 10M")
                controllerVM.succeed(
                    textwrap.dedent(f"""
                    cat > /tmp/{dev}.xml << EOF
                    <disk type='file' device='disk'>
                        <source file='/tmp/{dev}.img'/>
                        <target dev='{dev}' bus='virtio'/>
                        <driver type='raw' queues='2' queue_size='256'{cache_attr}/>
                    </disk>
                    EOF
                    """).strip()
                )
                hotplug(
                    controllerVM,
                    f"virsh attach-device testvm /tmp/{dev}.xml --persistent",
                )

            infoJson = json.loads(
                controllerVM.succeed(
                    "ch-remote --api-socket /run/libvirt/ch/testvm-socket info"
                )
            )
            chDisks = {disk["path"]: disk for disk in infoJson["config"]["disks"]}

            for dev, cache, direct in DISKS:
                # The guest may name disks differently than the libvirt
                # target. This is fine as all disks use the same queues.
                self.assertEqual(
                    ssh(
                        controllerVM,
                        f"find /sys/block/{dev}/mq -mindepth 1 -maxdepth 1 -type d | wc -l",
                    ).strip(),
                    "2",
                    f"{dev} should expose all configured virtio-blk queues",
                )

                disk = chDisks[f"/tmp/{dev}.img"]
                self.assertEqual(
                    disk["queue_size"],
                    256,
                    f"{dev} should use the configured queue size",
                )
                self.assertEqual(
                    disk["direct"],
                    direct,
                    f"{dev} with cache={cache or 'default'} should "
                    f"{'' if direct else 'not '}use direct I/O",
                )
        finally:
            controllerVM.succeed(
                "rm -f "
                + " ".join(f"/tmp/{dev}.img /tmp/{dev}.xml" for dev, _, _ in DISKS)
            )

    def test_boot_index(self):
        """
        Test that libvirt `bootindex` settings are applied correctly.

        The `bootindex` option is passed to CH, from which CH creates a
        `fw_cfg` device and populates it with a `bootorder` entry. Next
        in the chain is OVMF, which is responsible to read the
        `bootorder` entry and respect the hints. Last in the chain is
        the guest which we use to read from the `fw_cfg` device in this
        test.

        The whole tests performs 4 boots in a row:
            1) Cirros as the main image
            2) NixOS in an emulated rescue mode to show that boot order
               hints are respected
            3) A second "rescue mode"-style boot that uses a domain XML
               identical to 2), expect for the boot indices that give
               Cirros precedence this time.
            4) We boot the main image again to show that this is still
               possible and there is not sate left that prevents us from
               doing so.
        """

        CIRROS_LABEL = "cirros-rootfs"
        NIXOS_LABEL = "nixos"

        def is_shutoff():
            return (
                controllerVM.execute('virsh domstate testvm | grep "shut off"')[0] == 0
            )

        def check_cirros_booted():
            """
            Check that NixOS was booted by:
                * Connecting with the correct credentials
                * Checking the VENDOR_NAME
                * Asserting that all disks we expect to see are present
                  with the correct disk labels

            This function **does not** terminate the VM after all checks passed.
            """
            # The VM boot takes very long (due to DHCP on the default interface
            # which doesn't use DHCP).
            # The SSH credentials only work for Cirros, so we don't grep os-release.
            wait_for_ssh(
                controllerVM,
                user="cirros",
                password="gocubsgo",
                ip="192.168.3.42",
                # The VM boot is very slow as it tries to perform DHCP on all
                # interfaces.
                retries=350,
            )
            attached_disks = get_attached_labeled_disks(
                controllerVM,
                user="cirros",
                password="gocubsgo",
                ip="192.168.3.42",
            )
            cirros_labeled_disks = list(
                filter(lambda d: d.label == CIRROS_LABEL, attached_disks)
            )
            self.assertEqual(
                len(cirros_labeled_disks),
                1,
                "Expect exactly one disk labeled cirros",
            )
            self.assertEqual(
                cirros_labeled_disks[0].device,
                "vda1",
                "The disk should be listed as vda",
            )

        def check_nixos_booted():
            """
            Check that NixOS was booted by:
                * Connecting with the correct credentials
                * Checking the VENDOR_NAME
                * Asserting the correct fw_cfg entry
                * Asserting that all disks we expect to see are present
                  with the correct disk labels

            This function terminates the VM after all tests succeed.
            """
            wait_for_ssh(controllerVM)
            # Assert NixOS runs. As the Cirros image uses different credentials we
            # actually might see a time out here if the wrong image was booted.
            ssh_result: str = ssh(
                controllerVM, "cat /etc/os-release | grep VENDOR_NAME"
            )
            self.assertEqual(
                ssh_result,
                "VENDOR_NAME=NixOS\n",
                f"Should have booted NixOS, got {ssh_result}",
            )
            # Assert the correct boot order entry.
            ssh_result: str = ssh(
                controllerVM, "cat /sys/firmware/qemu_fw_cfg/by_name/bootorder/raw"
            )
            # The BDF is hardcoded so this assertion fails if `common.nix` is changed without updating
            # this test.
            self.assertIn(
                "/pci@i0cf8/scsi@1f/disk@0,0",
                ssh_result,
                f"bootorder should contain the correct disk path, got {ssh_result}. You might check the\
                    expected BDF if you changed the domain XML recently.",
            )
            # Assert that there is one disk with the NixOS label and one with the
            # Cirros label connected.
            attached_disks = get_attached_labeled_disks(
                controllerVM,
            )
            # Assert that the boot and root partition of the cirros disk as well as the NixOS root
            # partition are attached.
            self.assertEqual(
                len(attached_disks), 3, "There should be three labeled disks."
            )
            self.assertEqual(
                len(list(filter(lambda d: NIXOS_LABEL in d.label, attached_disks))),
                1,
                "There should be one NixOS labeled disk.",
            )
            self.assertEqual(
                len(list(filter(lambda d: CIRROS_LABEL in d.label, attached_disks))),
                1,
                "There should be one Cirros labeled disk.",
            )
            nixos_disk = list(filter(lambda d: NIXOS_LABEL in d.label, attached_disks))[
                0
            ]
            cirros_disk = list(
                filter(lambda d: CIRROS_LABEL in d.label, attached_disks)
            )[0]
            # Prevent false positives by failing if the natural boot order would give the NixOS disk
            # precedence over the Cirros image.
            self.assertTrue(
                nixos_disk.bdf.attached_to_same_bus(cirros_disk.bdf),
                "Expected both disks to be attached to the same PCI bus. This might be a bug. Did you change the XMLs?",
            )
            self.assertGreater(
                nixos_disk.bdf.device,
                cirros_disk.bdf.device,
                "Detected a bug. The test is likely to yield a false positive because the BDF of the \
                    Cirros disk is greater than that of the NixOS rescue image, which gives NixOS \
                    precedence in the boot order.",
            )
            # Check the disk IDs
            self.assertEqual(
                nixos_disk.device,
                "vdb",
                "Expect that the NixOS image is the second disk in the system",
            )
            self.assertEqual(
                cirros_disk.device,
                "vda1",
                "Expect that the disk ID of the cirros root file system did not change",
            )
            controllerVM.succeed("virsh shutdown testvm")
            wait_until_succeed(is_shutoff, ctx="testvm shut off")

        def do_cirros_boot():
            """
            Helper to boot the Cirros only domain.

            Key feature is that we check that the number of disks is as
            we expect for a Cirros only boot.
            """
            controllerVM.succeed("virsh define /etc/domain-chv-cirros.xml")
            controllerVM.succeed("virsh start testvm")
            controllerVM.succeed(
                "virsh attach-device testvm /etc/new_interface_type_network.xml"
            )
            check_cirros_booted()
            attached_disks = get_attached_labeled_disks(
                controllerVM,
                user="cirros",
                password="gocubsgo",
                ip="192.168.3.42",
            )
            self.assertEqual(
                len(attached_disks),
                2,
                "We expect the boot and the root partitions",
            )
            controllerVM.succeed("virsh shutdown testvm")
            wait_until_succeed(is_shutoff, ctx="testvm shut off")

        def do_boot_with_boot_index(boot_cirros_first: bool):
            """
            We boot one of either domains whose disks have a `boot
            index` assigned.

            :param boot_cirros_first: Use the domain XML that assigns a
                lower boot index (higher boot priority) to Cirros
            """
            if boot_cirros_first is True:
                controllerVM.succeed(
                    "virsh define /etc/domain-chv-boot-index-cirros-first.xml"
                )
            else:
                controllerVM.succeed(
                    "virsh define /etc/domain-chv-boot-index-nixos-first.xml"
                )
            controllerVM.succeed("virsh start testvm")
            # While the first disk contains the Cirros image, we actually want to
            # boot NixOS. In case the boot order override doesn't work, the guest
            # will run Cirros. The result is that the ssh connection below fails.
            if boot_cirros_first is True:
                controllerVM.succeed(
                    "virsh attach-device testvm /etc/new_interface_type_network.xml"
                )
                check_cirros_booted()
                attached_disks = get_attached_labeled_disks(
                    controllerVM,
                    user="cirros",
                    password="gocubsgo",
                    ip="192.168.3.42",
                )
                # In contrast to the Cirros only boot we now also expect
                # the NixOS disk to be present.
                self.assertEqual(
                    len(attached_disks),
                    3,
                    "We expect the boot and the root partitions + the NixOS partition.",
                )
                controllerVM.succeed("virsh shutdown testvm")
                wait_until_succeed(is_shutoff, ctx="testvm shut off")
            else:
                check_nixos_booted()

        # First boot the machine as it would be a regular guest.
        do_cirros_boot()
        # First rescue boot. The disk from the first boot is attached
        # but we boot NixOS instead of Cirros. We check that the Cirros
        # disk is present. If the following boot is successful then we
        # have proof that OpenStack's rescue workflow works.
        do_boot_with_boot_index(boot_cirros_first=False)
        # We do a second "rescue" like boot. This time we swap the boot
        # order around, thus boot Cirros first and check that the NixOS
        # disk is present.
        do_boot_with_boot_index(boot_cirros_first=True)
        # As a last test we check that we can still boot the original
        # domain and that all devices have the same addresses as when we
        # did the first boot.
        do_cirros_boot()


def suite():
    # Test cases sorted in alphabetical order.
    testcases = [
        LibvirtTests.test_add_remove_add_net_dev,
        LibvirtTests.test_bdf_domain_defs_in_sync_after_transient_hotplug,
        LibvirtTests.test_bdf_domain_defs_in_sync_after_transient_unplug,
        LibvirtTests.test_bdf_invalid_device_id,
        LibvirtTests.test_bdf_valid_device_id_with_function_id,
        LibvirtTests.test_bdfs_implicitly_assigned_same_after_recreate,
        LibvirtTests.test_boot_index,
        LibvirtTests.test_boot_not_enough_memory_16MiB,
        LibvirtTests.test_boot_not_enough_memory_32MiB,
        LibvirtTests.test_boot_triple_fault,
        LibvirtTests.test_ch_endpoint_network_announcements,
        LibvirtTests.test_cirros_image,
        LibvirtTests.test_configured_queues_exceed_253,
        LibvirtTests.test_disk_is_locked,
        LibvirtTests.test_disk_multi_queue,
        LibvirtTests.test_disk_resize_qcow2,
        LibvirtTests.test_disk_resize_raw,
        LibvirtTests.test_domain_with_many_devices_without_explicit_bdf,
        LibvirtTests.test_event_handler_teardown_on_virtchd_restart,
        LibvirtTests.test_failed_disk_hotplug_releases_pci_slot,
        LibvirtTests.test_hotplug,
        LibvirtTests.test_libvirt_default_net_prefix_triggers_desynchronizing,
        LibvirtTests.test_libvirt_event_stop_failed,
        LibvirtTests.test_libvirt_restart,
        LibvirtTests.test_list_cpu_models,
        LibvirtTests.test_list_smbios_biosinfo,
        LibvirtTests.test_list_smbios_host,
        LibvirtTests.test_list_smbios_oem_strings,
        LibvirtTests.test_list_smbios_sysinfo,
        LibvirtTests.test_log_format,
        LibvirtTests.test_managedsave,
        LibvirtTests.test_managedsave_survives_virtchd_restart,
        LibvirtTests.test_memory_prefault,
        LibvirtTests.test_nested_chv_guest,
        LibvirtTests.test_network_hotplug_attach_detach_persistent,
        LibvirtTests.test_network_hotplug_attach_detach_transient,
        LibvirtTests.test_network_hotplug_persistent_transient_detach_vm_restart,
        LibvirtTests.test_network_hotplug_persistent_vm_restart,
        LibvirtTests.test_network_hotplug_transient_vm_restart,
        LibvirtTests.test_network_offloads,
        LibvirtTests.test_numa_topology,
        LibvirtTests.test_pause_resume_during_boot,
        LibvirtTests.test_reboot_during_write,
        LibvirtTests.test_reboot_externallytriggered,
        LibvirtTests.test_reboot_guestinduced,
        LibvirtTests.test_save_restore_during_boot,
        LibvirtTests.test_serial_file_output,
        LibvirtTests.test_serial_tcp,
        LibvirtTests.test_shutdown,
        LibvirtTests.test_statistics,
        LibvirtTests.test_statistics_multiple_domains,
        LibvirtTests.test_statistics_values_block,
        LibvirtTests.test_statistics_values_cpu,
        LibvirtTests.test_statistics_values_interface,
        LibvirtTests.test_statistics_values_memory,
        LibvirtTests.test_suspend_resume,
        LibvirtTests.test_virsh_console_works_with_pty,
    ]

    suite = unittest.TestSuite()
    for testcaseMethod in testcases:
        suite.addTest(LibvirtTests(testcaseMethod.__name__))
    return suite


runner = JUnitTestRunner()
if not runner.run(suite()).wasSuccessful():
    raise Exception("Test Run unsuccessful")
