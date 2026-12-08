/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Types.h>
#include <AK/Vector.h>
#include <Kernel/Bus/PCI/Device.h>
#include <Kernel/Bus/VirtIO/Device.h>
#include <Kernel/Devices/Storage/StorageController.h>
#include <Kernel/Devices/Storage/StorageDevice.h>
#include <Kernel/Locking/Spinlock.h>

namespace Kernel {

class VirtIOSCSIController;

// One logical unit (disk) behind a virtio-scsi host adapter.
class VirtIOSCSIDisk final : public StorageDevice {
    friend class VirtIOSCSIController;

public:
    // ^StorageDevice
    virtual CommandSet command_set() const override { return CommandSet::SCSI; }

    // ^BlockDevice
    virtual void start_request(AsyncBlockDeviceRequest&) override;

    u16 scsi_target() const { return m_target; }
    u16 scsi_lun() const { return m_lun; }

private:
    VirtIOSCSIDisk(VirtIOSCSIController&, StorageDevice::LUNAddress, u32 hardware_relative_controller_id,
        u16 target, u16 lun, size_t block_size, u64 max_addressable_block);

    VirtIOSCSIController& m_controller;
    u16 const m_target;
    u16 const m_lun;
};

// A virtio-scsi host adapter (VIRTIO 1.2 section 5.6). Minimal: it scans
// targets for LUN 0 disks, then runs one READ(16)/WRITE(16) at a time on the
// first request queue. No hotplug, no task management, no event queue.
class VirtIOSCSIController final : public StorageController
    , public VirtIO::Device {
public:
    static bool is_handled(PCI::DeviceIdentifier const&);
    static ErrorOr<NonnullRefPtr<VirtIOSCSIController>> create(PCI::DeviceIdentifier const&);

    // ^StorageController
    virtual LockRefPtr<StorageDevice> device(u32 index) const override;
    virtual size_t devices_count() const override { return m_disks.size(); }

    void start_request(VirtIOSCSIDisk&, AsyncBlockDeviceRequest&);

protected:
    // ^StorageController
    virtual void complete_current_request(AsyncDeviceRequest::RequestResult) override;

    // ^VirtIO::Device
    virtual StringView class_name() const override { return "VirtIOSCSIController"sv; }
    virtual ErrorOr<void> initialize_virtio_resources() override;
    virtual void handle_queue_update(u16 queue_index) override;
    virtual ErrorOr<void> handle_device_config_change() override;

private:
    explicit VirtIOSCSIController(NonnullOwnPtr<VirtIO::TransportEntity>);

    struct CommandResult {
        u8 response { 0xff }; // virtio-scsi response code (0 = OK)
        u8 status { 0xff };   // SCSI status byte (0 = GOOD)
        u8 sense_key { 0 };
    };

    // Fills the request header for target/lun with the given CDB, and queues it
    // with data_size bytes of m_data_buf (device-writable if data_in).
    ErrorOr<void> submit(u16 target, u16 lun, ReadonlyBytes cdb, size_t data_size, bool data_in);
    CommandResult read_result() const;

    ErrorOr<CommandResult> run_polled(u16 target, u16 lun, ReadonlyBytes cdb, size_t data_size, bool data_in);
    ErrorOr<void> scan();
    ErrorOr<void> probe(u16 target, u16 lun);

    ErrorOr<void> maybe_start_request(VirtIOSCSIDisk&, AsyncBlockDeviceRequest&);
    void respond();

    Vector<LockRefPtr<VirtIOSCSIDisk>> m_disks;

    OwnPtr<Memory::Region> m_header_buf; // request header, then response
    OwnPtr<Memory::Region> m_data_buf;
    u32 m_max_target { 0 };
    bool m_polling { false };
    size_t m_current_data_size { 0 };

    SpinlockProtected<RefPtr<AsyncBlockDeviceRequest>, LockRank::None> m_current_request {};
};

}
