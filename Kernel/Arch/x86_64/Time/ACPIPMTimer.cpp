/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Kernel/Arch/x86_64/IO.h>
#include <Kernel/Arch/x86_64/Time/ACPIPMTimer.h>
#include <Kernel/Firmware/ACPI/Parser.h>

namespace Kernel {

ErrorOr<NonnullLockRefPtr<ACPIPMTimer>> ACPIPMTimer::try_create()
{
    auto* parser = ACPI::Parser::the();
    if (!parser)
        return ENODEV;
    auto port = parser->pm_timer_port();
    if (!port.has_value() || port.value() == 0)
        return ENODEV;
    bool is_32bit = parser->hardware_features().timer_value_extension;
    auto timer = TRY(adopt_nonnull_lock_ref_or_enomem(new (nothrow) ACPIPMTimer(port.value(), is_32bit)));

    // Make sure the counter actually runs before relying on it.
    u32 first = IO::in32(timer->m_port) & timer->m_mask;
    for (size_t i = 0; i < 1'000'000; ++i) {
        if ((IO::in32(timer->m_port) & timer->m_mask) != first) {
            dmesgln("ACPI PM timer: {}-bit counter at I/O port {:#x}", is_32bit ? 32 : 24, timer->m_port);
            return timer;
        }
    }
    dmesgln("ACPI PM timer: counter at I/O port {:#x} does not run", timer->m_port);
    return ENODEV;
}

ACPIPMTimer::ACPIPMTimer(u16 port, bool is_32bit)
    : TimeSource(TimeSource::CounterSize::Bits64)
    , m_port(port)
    , m_mask(is_32bit ? 0xffff'ffffu : 0x00ff'ffffu)
{
    m_last_hardware_value = IO::in32(m_port) & m_mask;
}

u64 ACPIPMTimer::read_counter_raw() const
{
    SpinlockLocker locker(m_lock);
    u32 now = IO::in32(m_port) & m_mask;
    u32 delta = (now - m_last_hardware_value) & m_mask;
    m_last_hardware_value = now;
    m_extended_value += delta;
    return m_extended_value;
}

}
