/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Endian.h>
#include <Kernel/Arch/Delay.h>
#include <Kernel/Bus/PCI/API.h>
#include <Kernel/Bus/PCI/IDs.h>
#include <Kernel/Bus/VirtIO/Transport/PCIe/TransportLink.h>
#include <Kernel/Devices/Storage/StorageManagement.h>
#include <Kernel/Devices/Storage/VirtIO/VirtIOSCSIController.h>
#include <Kernel/Memory/MemoryManager.h>
#include <Kernel/Tasks/WorkQueue.h>

namespace Kernel {

// From the Virtual I/O Device (VIRTIO) Version 1.2 spec, section 5.6.
namespace VirtIOSCSI {

static constexpr u16 CONTROLQ = 0;
static constexpr u16 EVENTQ = 1;
static constexpr u16 REQUESTQ = 2;

// Device configuration layout.
static constexpr u32 CONFIG_SENSE_SIZE = 20;
static constexpr u32 CONFIG_CDB_SIZE = 24;
static constexpr u32 CONFIG_MAX_TARGET = 30;

// We tell the device these sizes, which are also its defaults.
static constexpr u32 CDB_SIZE = 32;
static constexpr u32 SENSE_SIZE = 96;

struct [[gnu::packed]] RequestHeader {
    u8 lun[8];
    LittleEndian<u64> id;
    u8 task_attr;
    u8 prio;
    u8 crn;
    u8 cdb[CDB_SIZE];
};

struct [[gnu::packed]] Response {
    LittleEndian<u32> sense_len;
    LittleEndian<u32> residual;
    LittleEndian<u16> status_qualifier;
    u8 status;
    u8 response;
    u8 sense[SENSE_SIZE];
};

static constexpr size_t RESPONSE_OFFSET = 128;
static_assert(sizeof(RequestHeader) <= RESPONSE_OFFSET);
static_assert(RESPONSE_OFFSET + sizeof(Response) <= PAGE_SIZE);

static constexpr u8 S_OK = 0;
static constexpr u8 S_BAD_TARGET = 3;

static constexpr u8 SCSI_STATUS_GOOD = 0x00;
static constexpr u8 SCSI_STATUS_CHECK_CONDITION = 0x02;
static constexpr u8 SENSE_KEY_UNIT_ATTENTION = 0x6;

static constexpr u8 OP_TEST_UNIT_READY = 0x00;
static constexpr u8 OP_INQUIRY = 0x12;
static constexpr u8 OP_READ_CAPACITY_10 = 0x25;
static constexpr u8 OP_READ_16 = 0x88;
static constexpr u8 OP_WRITE_16 = 0x8A;
static constexpr u8 OP_SERVICE_ACTION_IN_16 = 0x9E;
static constexpr u8 SA_READ_CAPACITY_16 = 0x10;

// Targets to scan at most, whatever the device says: enough for any VPS.
static constexpr u32 MAX_TARGETS_TO_SCAN = 16;

}

using namespace VirtIOSCSI;

static constexpr u64 INFLIGHT_BUFFER_SIZE = PAGE_SIZE * 16; // same as virtio-blk

// ===== VirtIOSCSIDisk =====

VirtIOSCSIDisk::VirtIOSCSIDisk(VirtIOSCSIController& controller, StorageDevice::LUNAddress lun_address, u32 hardware_relative_controller_id,
    u16 target, u16 lun, size_t block_size, u64 max_addressable_block)
    : StorageDevice(lun_address, hardware_relative_controller_id, block_size, max_addressable_block)
    , m_controller(controller)
    , m_target(target)
    , m_lun(lun)
{
}

void VirtIOSCSIDisk::start_request(AsyncBlockDeviceRequest& request)
{
    m_controller.start_request(*this, request);
}

// ===== VirtIOSCSIController =====

bool VirtIOSCSIController::is_handled(PCI::DeviceIdentifier const& device_identifier)
{
    auto id = device_identifier.hardware_id();
    return id.vendor_id == PCI::VendorID::VirtIO
        && (id.device_id == PCI::DeviceID::VirtIOSCSI || id.device_id == PCI::DeviceID::VirtIOSCSIModern);
}

ErrorOr<NonnullRefPtr<VirtIOSCSIController>> VirtIOSCSIController::create(PCI::DeviceIdentifier const& device_identifier)
{
    auto transport_link = TRY(VirtIO::PCIeTransportLink::create(device_identifier));
    auto controller = TRY(adopt_nonnull_ref_or_enomem(new (nothrow) VirtIOSCSIController(move(transport_link))));
    TRY(controller->initialize_virtio_resources());
    return controller;
}

VirtIOSCSIController::VirtIOSCSIController(NonnullOwnPtr<VirtIO::TransportEntity> transport)
    : StorageController(StorageManagement::generate_controller_id())
    , VirtIO::Device(move(transport))
{
}

ErrorOr<void> VirtIOSCSIController::initialize_virtio_resources()
{
    TRY(VirtIO::Device::initialize_virtio_resources());

    m_header_buf = TRY(MM.allocate_contiguous_kernel_region(
        PAGE_SIZE, "VirtIOSCSI header_buf"sv, Memory::Region::Access::Read | Memory::Region::Access::Write));
    m_data_buf = TRY(MM.allocate_contiguous_kernel_region(
        INFLIGHT_BUFFER_SIZE, "VirtIOSCSI data_buf"sv, Memory::Region::Access::Read | Memory::Region::Access::Write));

    TRY(negotiate_features([&](u64) {
        return 0; // No hotplug, no T10 PI: the basic feature set is enough.
    }));

    auto const* config = TRY(transport_entity().get_config(VirtIO::ConfigurationType::Device));
    transport_entity().config_write32(*config, CONFIG_SENSE_SIZE, SENSE_SIZE);
    transport_entity().config_write32(*config, CONFIG_CDB_SIZE, CDB_SIZE);
    m_max_target = transport_entity().config_read16(*config, CONFIG_MAX_TARGET);

    TRY(setup_queues(3)); // control, event, first request queue
    finish_init();

    TRY(scan());
    dmesgln("VirtIOSCSI: found {} disk(s), max target {}", m_disks.size(), m_max_target);
    return {};
}

ErrorOr<void> VirtIOSCSIController::handle_device_config_change()
{
    return {};
}

ErrorOr<void> VirtIOSCSIController::submit(u16 target, u16 lun, ReadonlyBytes cdb, size_t data_size, bool data_in)
{
    VERIFY(cdb.size() <= CDB_SIZE);
    if (data_size > m_data_buf->size())
        return Error::from_errno(ENOMEM);

    auto& queue = get_queue(REQUESTQ);
    SpinlockLocker queue_lock(queue.lock());
    VirtIO::QueueChain chain(queue);

    auto* header = reinterpret_cast<RequestHeader*>(m_header_buf->vaddr().as_ptr());
    __builtin_memset(m_header_buf->vaddr().as_ptr(), 0, sizeof(RequestHeader));
    // Single-level LUN addressing (VIRTIO 1.2 5.6.6.1).
    header->lun[0] = 1;
    header->lun[1] = static_cast<u8>(target);
    header->lun[2] = static_cast<u8>((lun >> 8) | 0x40);
    header->lun[3] = static_cast<u8>(lun & 0xff);
    header->id = 1;
    __builtin_memcpy(header->cdb, cdb.data(), cdb.size());

    auto* response = reinterpret_cast<Response*>(m_header_buf->vaddr().offset(RESPONSE_OFFSET).as_ptr());
    __builtin_memset(m_header_buf->vaddr().offset(RESPONSE_OFFSET).as_ptr(), 0, sizeof(Response));
    response->response = 0xff;

    auto header_paddr = m_header_buf->physical_page(0)->paddr();
    auto data_paddr = m_data_buf->physical_page(0)->paddr();

    // Device-readable parts come first, then device-writable ones.
    chain.add_buffer_to_chain(header_paddr, sizeof(RequestHeader), VirtIO::BufferType::DeviceReadable);
    if (data_size > 0 && !data_in)
        chain.add_buffer_to_chain(data_paddr, data_size, VirtIO::BufferType::DeviceReadable);
    chain.add_buffer_to_chain(header_paddr.offset(RESPONSE_OFFSET), sizeof(Response), VirtIO::BufferType::DeviceWritable);
    if (data_size > 0 && data_in)
        chain.add_buffer_to_chain(data_paddr, data_size, VirtIO::BufferType::DeviceWritable);
    supply_chain_and_notify(REQUESTQ, chain);
    return {};
}

VirtIOSCSIController::CommandResult VirtIOSCSIController::read_result() const
{
    auto const* response = reinterpret_cast<Response const*>(m_header_buf->vaddr().offset(RESPONSE_OFFSET).as_ptr());
    CommandResult result;
    result.response = response->response;
    result.status = response->status;
    // Fixed-format sense data: the key is the low nibble of byte 2.
    if (response->sense_len >= 3)
        result.sense_key = response->sense[2] & 0xf;
    return result;
}

ErrorOr<VirtIOSCSIController::CommandResult> VirtIOSCSIController::run_polled(u16 target, u16 lun, ReadonlyBytes cdb, size_t data_size, bool data_in)
{
    // Only used while scanning, before any disk exists, so nothing else uses the queue.
    m_polling = true;
    ScopeGuard stop_polling = [&] { m_polling = false; };

    TRY(submit(target, lun, cdb, data_size, data_in));

    auto& queue = get_queue(REQUESTQ);
    for (size_t waited_ms = 0; waited_ms < 5000; ++waited_ms) {
        {
            SpinlockLocker queue_lock(queue.lock());
            if (queue.new_data_available()) {
                size_t used;
                auto chain = queue.pop_used_buffer_chain(used);
                chain.release_buffer_slots_to_queue();
                return read_result();
            }
        }
        microseconds_delay(1000);
    }
    dmesgln("VirtIOSCSI: command {:#02x} to target {} timed out", cdb[0], target);
    return Error::from_errno(ETIMEDOUT);
}

ErrorOr<void> VirtIOSCSIController::scan()
{
    u32 last_target = min(m_max_target, MAX_TARGETS_TO_SCAN - 1);
    for (u16 target = 0; target <= last_target; ++target) {
        if (auto result = probe(target, 0); result.is_error())
            dbgln("VirtIOSCSI: target {}: {}", target, result.error());
    }
    return {};
}

ErrorOr<void> VirtIOSCSIController::probe(u16 target, u16 lun)
{
    // INQUIRY: is there a disk here?
    u8 inquiry[6] = { OP_INQUIRY, 0, 0, 0, 36, 0 };
    auto result = TRY(run_polled(target, lun, { inquiry, sizeof(inquiry) }, 36, true));
    if (result.response == S_BAD_TARGET)
        return {}; // Nothing on this target.
    if (result.response != S_OK || result.status != SCSI_STATUS_GOOD)
        return Error::from_errno(EIO);
    u8 peripheral = m_data_buf->vaddr().as_ptr()[0];
    if ((peripheral >> 5) != 0 || (peripheral & 0x1f) != 0) {
        dbgln("VirtIOSCSI: target {} lun {} is not a disk ({:#02x})", target, lun, peripheral);
        return {};
    }

    // TEST UNIT READY, retrying past the UNIT ATTENTION a fresh device reports.
    for (int attempt = 0; attempt < 5; ++attempt) {
        u8 tur[6] = { OP_TEST_UNIT_READY, 0, 0, 0, 0, 0 };
        result = TRY(run_polled(target, lun, { tur, sizeof(tur) }, 0, false));
        if (result.response == S_OK && result.status == SCSI_STATUS_GOOD)
            break;
    }

    // READ CAPACITY(10), then (16) if the disk is 2 TiB or more.
    u64 last_lba = 0;
    u32 block_size = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        u8 cap10[10] = { OP_READ_CAPACITY_10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        result = TRY(run_polled(target, lun, { cap10, sizeof(cap10) }, 8, true));
        if (result.response == S_OK && result.status == SCSI_STATUS_GOOD)
            break;
        if (!(result.status == SCSI_STATUS_CHECK_CONDITION && result.sense_key == SENSE_KEY_UNIT_ATTENTION))
            return Error::from_errno(EIO);
    }
    if (result.response != S_OK || result.status != SCSI_STATUS_GOOD)
        return Error::from_errno(EIO);
    auto const* data = m_data_buf->vaddr().as_ptr();
    last_lba = AK::convert_between_host_and_big_endian(*reinterpret_cast<u32 const*>(data));
    block_size = AK::convert_between_host_and_big_endian(*reinterpret_cast<u32 const*>(data + 4));
    if (last_lba == 0xffffffff) {
        u8 cap16[16] = { OP_SERVICE_ACTION_IN_16, SA_READ_CAPACITY_16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0 };
        result = TRY(run_polled(target, lun, { cap16, sizeof(cap16) }, 32, true));
        if (result.response != S_OK || result.status != SCSI_STATUS_GOOD)
            return Error::from_errno(EIO);
        last_lba = AK::convert_between_host_and_big_endian(*reinterpret_cast<u64 const*>(data));
        block_size = AK::convert_between_host_and_big_endian(*reinterpret_cast<u32 const*>(data + 8));
    }
    if (block_size == 0 || block_size > PAGE_SIZE || (block_size % 512) != 0) {
        dmesgln("VirtIOSCSI: target {} has unsupported block size {}", target, block_size);
        return Error::from_errno(ENOTSUP);
    }

    auto index = m_disks.size();
    auto lun_address = StorageDevice::LUNAddress { controller_id(), (u32)index, 0 };
    auto disk = TRY(adopt_nonnull_lock_ref_or_enomem(new (nothrow) VirtIOSCSIDisk(
        *this, lun_address, hardware_relative_controller_id(), target, lun, block_size, last_lba)));
    TRY(m_disks.try_append(disk));
    dmesgln("VirtIOSCSI: target {} lun {}: {} blocks of {} bytes", target, lun, last_lba + 1, block_size);
    return {};
}

LockRefPtr<StorageDevice> VirtIOSCSIController::device(u32 index) const
{
    return m_disks[index];
}

void VirtIOSCSIController::complete_current_request(AsyncDeviceRequest::RequestResult)
{
    VERIFY_NOT_REACHED();
}

void VirtIOSCSIController::start_request(VirtIOSCSIDisk& disk, AsyncBlockDeviceRequest& request)
{
    m_current_request.with([&](auto& current_request) {
        VERIFY(current_request.is_null());
        current_request = request;
    });

    if (maybe_start_request(disk, request).is_error()) {
        m_current_request.with([&](auto& current_request) {
            current_request.clear();
        });
        request.complete(AsyncDeviceRequest::Failure);
    }
}

ErrorOr<void> VirtIOSCSIController::maybe_start_request(VirtIOSCSIDisk& disk, AsyncBlockDeviceRequest& request)
{
    u64 data_size = (u64)disk.block_size() * request.block_count();
    if (request.buffer_size() < data_size) {
        dmesgln("VirtIOSCSI: not enough space in the request buffer.");
        return Error::from_errno(EINVAL);
    }
    if (m_data_buf->size() < data_size) {
        dmesgln("VirtIOSCSI: not enough space in the internal buffer.");
        return Error::from_errno(ENOMEM);
    }

    bool is_read;
    if (request.request_type() == AsyncBlockDeviceRequest::Read) {
        is_read = true;
    } else if (request.request_type() == AsyncBlockDeviceRequest::Write) {
        is_read = false;
        TRY(request.read_from_buffer(request.buffer(), m_data_buf->vaddr().as_ptr(), data_size));
    } else {
        return Error::from_errno(EINVAL);
    }

    m_current_data_size = data_size;
    u8 cdb[16] = {};
    cdb[0] = is_read ? OP_READ_16 : OP_WRITE_16;
    u64 lba = request.block_index();
    for (int i = 0; i < 8; ++i)
        cdb[2 + i] = static_cast<u8>(lba >> (56 - 8 * i));
    u32 count = request.block_count();
    for (int i = 0; i < 4; ++i)
        cdb[10 + i] = static_cast<u8>(count >> (24 - 8 * i));

    return submit(disk.scsi_target(), disk.scsi_lun(), { cdb, sizeof(cdb) }, data_size, is_read);
}

void VirtIOSCSIController::handle_queue_update(u16 queue_index)
{
    if (queue_index != REQUESTQ) {
        // We give the control and event queues no buffers, so nothing should come back.
        dbgln("VirtIOSCSI: unexpected update for queue {}", queue_index);
        return;
    }
    if (m_polling)
        return; // run_polled() collects the result itself.

    auto& queue = get_queue(REQUESTQ);
    SpinlockLocker queue_lock(queue.lock());
    size_t used;
    VirtIO::QueueChain popped_chain = queue.pop_used_buffer_chain(used);
    if (popped_chain.is_empty())
        return;
    popped_chain.release_buffer_slots_to_queue();

    auto work_result = g_io_work->try_queue([this]() {
        respond();
    });
    if (work_result.is_error())
        dmesgln("VirtIOSCSI: error starting response: {}", work_result.error());
}

void VirtIOSCSIController::respond()
{
    RefPtr<AsyncBlockDeviceRequest> request;
    m_current_request.with([&](auto& current_request) {
        request = current_request;
    });
    if (!request)
        return;

    auto result = read_result();
    bool ok = result.response == S_OK && result.status == SCSI_STATUS_GOOD;
    if (!ok)
        dmesgln("VirtIOSCSI: request failed: response {} status {:#02x} sense key {:#x}", result.response, result.status, result.sense_key);

    if (ok && request->request_type() == AsyncBlockDeviceRequest::Read) {
        if (auto res = request->write_to_buffer(request->buffer(), m_data_buf->vaddr().as_ptr(), m_current_data_size); res.is_error())
            dmesgln("VirtIOSCSI: failed to copy read data: {}", res.error());
    }

    // As in virtio-blk: free the slot before completing, since the caller may
    // send the next request straight away.
    m_current_request.with([&](auto& current_request) {
        current_request.clear();
    });
    request->complete(ok ? AsyncDeviceRequest::Success : AsyncDeviceRequest::Failure);
}

}
