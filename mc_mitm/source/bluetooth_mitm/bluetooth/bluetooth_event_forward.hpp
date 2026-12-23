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
#pragma once
#include <stratosphere.hpp>
#include "../../mcmitm_trace.hpp"

namespace ams::bluetooth {

    // Hands an event to its client (btm or hid), waits until the client has read it and returns how many milliseconds
    // that took. One thread serves the core, hid and ble streams: while it waits here, no other bluetooth event is
    // delivered, so an event nobody reads gets a line of its own.
    inline s64 ForwardEvent(const char *stream, int event_type, os::SystemEvent &forward_event, os::Event &read_event) {
        // A read nobody waited for (SignalFakeEvent does not) leaves its token here. It would end the wait below at
        // once, and the next event could overwrite this one before the client reads it.
        if (read_event.TryWait()) {
            mitm::trace::Print("%s event %d: dropped a stale read token", stream, event_type);
        }

        const auto start = os::GetSystemTick();
        forward_event.Signal();
        if (!read_event.TimedWait(TimeSpan::FromMilliSeconds(500))) {
            mitm::trace::Print("%s event %d not read for 500 ms, holding back all bluetooth events", stream, event_type);
            read_event.Wait();
        }
        return (os::GetSystemTick() - start).ToTimeSpan().GetMilliSeconds();
    }

}
