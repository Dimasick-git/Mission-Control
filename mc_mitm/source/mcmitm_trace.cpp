/*
 * Copyright (c) 2020-2026 ndeadly
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include "mcmitm_trace.hpp"
#include <switch.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>

namespace ams::mitm::trace {

    namespace {

        constexpr const char TracePath[] = "sdmc:/config/MissionControl/sleep_trace.log";
        constexpr size_t LineCount = 128;
        constexpr size_t LineSize = 120;
        constexpr s64 MaxFileSize = 256_KB;

        constinit os::SdkMutex g_lock;
        constinit char g_lines[LineCount][LineSize];
        constinit size_t g_head = 0;
        constinit size_t g_count = 0;
        constinit u32 g_dropped = 0;
        // Only the trace thread flushes.
        constinit char g_flush_buffer[LineCount * (LineSize + 1) + 64];
        constinit std::atomic<bool> g_suspended = false;
        // Held by the trace thread while it uses other services (fs, set:sys).
        constinit os::SdkMutex g_service_lock;

        constinit std::atomic<psc::PmState> g_power_state = psc::PmState_FullAwake;
        constinit os::Tick g_sleep_tick;

        constexpr size_t ThreadStackSize = 0x4000;
        alignas(os::ThreadStackAlignment) constinit u8 g_thread_stack[ThreadStackSize];
        constinit os::ThreadType g_thread;

    }

    void Print(const char *fmt, ...) {
        const u64 ms = os::ConvertToTimeSpan(os::GetSystemTick()).GetMilliSeconds();

        std::scoped_lock lk(g_lock);
        if (g_count == LineCount) {
            ++g_dropped;
            return;
        }

        char *line = g_lines[(g_head + g_count) % LineCount];
        const int n = std::snprintf(line, LineSize, "%lu.%03lu ", static_cast<unsigned long>(ms / 1000), static_cast<unsigned long>(ms % 1000));
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(line + n, LineSize - n, fmt, args);
        va_end(args);
        ++g_count;
    }

    namespace {

        // Wake events HOS arms before sleep; the number is the bit in WAKE (0-31) and WAKE2 (32-63).
        constexpr struct {
            u8 bit;
            const char *name;
        } WakeEvents[] = {
            { 0x04, "ExtconDetS" }, { 0x06, "Uart2Cts" }, { 0x07, "Uart3Cts" },  { 0x08, "WifiWakeAp" },
            { 0x0A, "ExtconDetU" }, { 0x0E, "CradleIrq" }, { 0x10, "RtcIrq" },   { 0x1B, "ButtonSlideSw" },
            { 0x22, "Bq24190Irq" }, { 0x23, "SdCd" },      { 0x30, "CamI2cSda" }, { 0x33, "PwrIntN" },
            { 0x34, "BtWakeAp" },
        };

        u32 ReadPmc(u32 offset) {
            constexpr u64 ApbdevPmc = 0x7000E400;
            u32 value = 0;
            static_cast<void>(svcReadWriteRegister(&value, ApbdevPmc + offset, 0, 0));
            return value;
        }

        void PrintWakeReason() {
            // Read everything before formatting: the status may be cleared as the rest of the system resumes.
            const u32 wake  = ReadPmc(0x014);
            const u32 wake2 = ReadPmc(0x168);
            const u32 mask  = ReadPmc(0x00C);
            const u32 mask2 = ReadPmc(0x160);
            const s64 slept = (os::GetSystemTick() - g_sleep_tick).ToTimeSpan().GetMilliSeconds();

            const u64 active = ((static_cast<u64>(wake2) << 32) | wake) & ((static_cast<u64>(mask2) << 32) | mask);
            char names[64] = {};
            size_t len = 0;
            for (const auto &event : WakeEvents) {
                if ((active & (UINT64_C(1) << event.bit)) && len < sizeof(names)) {
                    len += std::snprintf(names + len, sizeof(names) - len, " %s", event.name);
                }
            }
            Print("woke after %lld ms, WAKE %08x/%08x WAKE2 %08x/%08x:%s", static_cast<long long>(slept), wake, mask, wake2, mask2,
                  active ? (len ? names : " unnamed event") : " no wake bits");
        }

        void Suspend() {
            g_suspended = true;

            // The trace thread may be in the middle of a write. It checks the flag under this lock, so once we have had
            // the lock it stays away from the card until the console is awake.
            for (int i = 0; i < 100; ++i) {
                if (g_service_lock.TryLock()) {
                    g_service_lock.Unlock();
                    return;
                }
                os::SleepThread(TimeSpan::FromMilliSeconds(10));
            }
            Print("trace thread still busy after 1 s");
        }

    }

    void OnPowerState(psc::PmState state) {
        if (state == psc::PmState_EssentialServicesAwake) {
            PrintWakeReason();
        }
        Print("psc state %d", static_cast<int>(state));
        g_power_state = state;

        switch (state) {
            case psc::PmState_FullAwake:
            case psc::PmState_MinimumAwake:
                g_suspended = false;
                break;
            case psc::PmState_SleepReady:
            case psc::PmState_ShutdownReady:
                Suspend();
                break;
            case psc::PmState_EssentialServicesSleepReady:
                g_sleep_tick = os::GetSystemTick();
                break;
            default:
                break;
        }
    }

    bool IsInPowerTransition() {
        return g_power_state != psc::PmState_FullAwake;
    }

    void Flush() {
        char *buffer = g_flush_buffer;
        constexpr size_t BufferSize = sizeof(g_flush_buffer);
        size_t size = 0;
        {
            std::scoped_lock lk(g_lock);
            if (g_count == 0 && g_dropped == 0) {
                return;
            }
            for (; g_count > 0; --g_count, g_head = (g_head + 1) % LineCount) {
                size += std::snprintf(buffer + size, BufferSize - size, "%s\n", g_lines[g_head]);
            }
            if (g_dropped) {
                size += std::snprintf(buffer + size, BufferSize - size, "(dropped %u lines)\n", g_dropped);
                g_dropped = 0;
            }
        }

        fs::FileHandle file;
        if (R_FAILED(fs::OpenFile(std::addressof(file), TracePath, fs::OpenMode_Write | fs::OpenMode_AllowAppend))) {
            if (R_FAILED(fs::CreateFile(TracePath, 0)) ||
                R_FAILED(fs::OpenFile(std::addressof(file), TracePath, fs::OpenMode_Write | fs::OpenMode_AllowAppend))) {
                return;
            }
        }
        ON_SCOPE_EXIT { fs::CloseFile(file); };

        s64 offset = 0;
        if (R_FAILED(fs::GetFileSize(std::addressof(offset), file))) {
            return;
        }
        if (offset > MaxFileSize) {
            // Start over rather than growing without bound.
            if (R_FAILED(fs::SetFileSize(file, 0))) {
                return;
            }
            offset = 0;
        }
        static_cast<void>(fs::WriteFile(file, offset, buffer, size, fs::WriteOption::Flush));
    }

    namespace {

        // Airplane mode switches both radios off, but each can be switched on again: note what the console is set to.
        void TraceRadioFlags() {
            if (R_FAILED(setsysInitialize())) {
                return;
            }
            ON_SCOPE_EXIT { setsysExit(); };

            bool bluetooth = false, wifi = false;
            if (R_FAILED(setsysGetBluetoothEnableFlag(&bluetooth)) || R_FAILED(setsysGetWirelessLanEnableFlag(&wifi))) {
                return;
            }

            static constinit int s_last = -1;
            const int now = (bluetooth ? 1 : 0) | (wifi ? 2 : 0);
            if (now != s_last) {
                s_last = now;
                Print("settings: bluetooth %s, wifi %s", bluetooth ? "on" : "off", wifi ? "on" : "off");
            }
        }

        void TraceThreadFunc(void *) {
            for (u32 seconds = 0; ; ++seconds) {
                os::SleepThread(TimeSpan::FromSeconds(1));
                std::scoped_lock lk(g_service_lock);
                // While the console goes to sleep the SD card may already be suspending: keep lines for after wake.
                if (!g_suspended) {
                    if (seconds % 5 == 0 && !IsInPowerTransition()) {
                        TraceRadioFlags();
                    }
                    Flush();
                }
            }
        }

    }

    void Initialize() {
        if (R_SUCCEEDED(os::CreateThread(std::addressof(g_thread), TraceThreadFunc, nullptr, g_thread_stack, ThreadStackSize, 21))) {
            os::SetThreadNamePointer(std::addressof(g_thread), "mc::TraceThread");
            os::StartThread(std::addressof(g_thread));
        }
    }

}
