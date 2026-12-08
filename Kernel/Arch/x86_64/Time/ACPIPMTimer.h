/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Types.h>
#include <Kernel/Library/LockRefPtr.h>
#include <Kernel/Locking/Spinlock.h>
#include <Kernel/Time/TimeSource.h>

namespace Kernel {

// The ACPI power management timer: a free-running 24- or 32-bit counter at
// 3.579545 MHz, read from an I/O port named in the FADT. Every ACPI PC has
// one, so it is the time source of last resort when there is no HPET (many
// KVM hosts, e.g. VPS providers, turn the HPET off).
class ACPIPMTimer final : public TimeSource {
public:
    static constexpr u64 FREQUENCY = 3'579'545;

    static ErrorOr<NonnullLockRefPtr<ACPIPMTimer>> try_create();

    virtual HardwareTimerType timer_type() const override { return HardwareTimerType::ACPIPMTimer; }
    virtual StringView model() const override { return "ACPI PM timer"sv; }
    virtual u64 frequency() const override { return FREQUENCY; }

    // Extended in software to 64 bits, so it must be read at least once per
    // wrap of the hardware counter (4.7 s for 24 bits, 20 min for 32 bits).
    // The system timer reads the time source on every tick, so it is.
    virtual u64 read_counter_raw() const override;

private:
    ACPIPMTimer(u16 port, bool is_32bit);

    u16 m_port { 0 };
    u32 m_mask { 0 };
    mutable Spinlock<LockRank::None> m_lock;
    mutable u32 m_last_hardware_value { 0 };
    mutable u64 m_extended_value { 0 };
};

}
