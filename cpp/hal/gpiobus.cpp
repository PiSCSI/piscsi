//---------------------------------------------------------------------------
//
// SCSI Target Emulator PiSCSI
// for Raspberry Pi
//
// Powered by XM6 TypeG Technology.
// Copyright (C) 2016-2020 GIMONS
// Copyright (C) 2023 Uwe Seimet
//
//---------------------------------------------------------------------------

#include "hal/gpiobus.h"
#include "hal/sbc_version.h"
#include "hal/systimer.h"
#include <spdlog/spdlog.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#include <chrono>
#include <string_view>

using namespace std;

// Retain the exact GPIO sample that satisfied WaitSignal, without another
// GPIO read or decoding data bits on the critical handshake path.
namespace {
thread_local uint32_t last_wait_gpio_sample = 0;
}

bool GPIOBUS::Init(mode_e mode)
{
    GPIO_FUNCTION_TRACE

    // Save operation mode
    actmode = mode;

    return true;
}

//---------------------------------------------------------------------------
//
//	Receive command handshake
//
//---------------------------------------------------------------------------
int GPIOBUS::CommandHandShake(vector<uint8_t> &buf)
{
    // Only works in TARGET mode
    assert(actmode == mode_e::TARGET);
    GPIO_FUNCTION_TRACE

    DisableIRQ();
    const uint32_t entry = Acquire();

    // Report failures outside the IRQ-disabled region. Capture the
    // actual bus state first, before changing REQ or the SCSI phase.
    const auto fail = [&](const char* stage, int completed, int byte_index) {
        const uint32_t failed = Acquire();
        const bool req = GetREQ();
        const bool ack = GetACK();
        const bool bsy = GetBSY();
        const bool sel = GetSEL();
        const bool atn = GetATN();
        const bool rst = GetRST();
        const bool msg = GetMSG();
        const bool cd = GetCD();
        const bool io = GetSignal(PIN_IO);
        SetREQ(OFF);
        EnableIRQ();
        spdlog::warn(
            "Target CDB handshake failed: byte={}, completed={}, stage={}, "
            "entry GPIO=0x{:08x}, failure GPIO=0x{:08x}, "
            "REQ={}, ACK={}, BSY={}, SEL={}, ATN={}, RST={}, MSG={}, CD={}, IO={}",
            byte_index, completed, stage, entry, failed,
            req, ack, bsy, sel, atn, rst, msg, cd, io);
        return completed;
    };

    // Keep the normal REQ / ACK / sample / REQ release / ACK release
    // timing unchanged. Never sample an unacknowledged command byte.
    SetREQ(ON);
    if (!WaitACK(ON)) {
        return fail("first byte ACK assertion", 0, 0);
    }
    SysTimer::SleepNsec(SCSI_DELAY_BUS_SETTLE_DELAY_NS);
    buf[0] = GetDAT();
    SetREQ(OFF);
    if (!WaitACK(OFF)) {
        return fail("first byte ACK release", 0, 0);
    }

    // The ICD AdSCSI ST, AdSCSI Plus ST and AdSCSI Micro ST host adapters allow SCSI devices to be connected
    // to the ACSI bus of Atari ST/TT computers and some clones. ICD-aware drivers prepend a $1F byte in front
    // of the CDB (effectively resulting in a custom SCSI command) in order to get access to the full SCSI
    // command set. Native ACSI is limited to the low SCSI command classes with command bytes < $20.
    // Most other host adapters (e.g. LINK96/97 and the one by Inventronik) and also several devices (e.g.
    // UltraSatan or GigaFile) that can directly be connected to the Atari's ACSI port also support ICD
    // semantics. I fact, these semantics have become a standard in the Atari world.

    // PiSCSI becomes ICD compatible by ignoring the prepended $1F byte before processing the CDB.
    if (buf[0] == 0x1F) {
        SetREQ(ON);
        if (!WaitACK(ON)) {
            return fail("ICD opcode ACK assertion", 0, 0);
        }
        SysTimer::SleepNsec(SCSI_DELAY_BUS_SETTLE_DELAY_NS);
        buf[0] = GetDAT();
        SetREQ(OFF);
        if (!WaitACK(OFF)) {
            return fail("ICD opcode ACK release", 0, 0);
        }
    }

    const int command_byte_count = GetCommandByteCount(buf[0]);
    if (command_byte_count == 0) {
        EnableIRQ();
        spdlog::warn("Target CDB unsupported opcode: 0x{:02x}", buf[0]);
        return 0;
    }

    for (int i = 1; i < command_byte_count; ++i) {
        SetREQ(ON);
        if (!WaitACK(ON)) {
            return fail("ACK assertion", i, i);
        }
        SysTimer::SleepNsec(SCSI_DELAY_BUS_SETTLE_DELAY_NS);
        buf[i] = GetDAT();
        SetREQ(OFF);
        if (!WaitACK(OFF)) {
            return fail("ACK release", i, i);
        }
    }

    EnableIRQ();
    return command_byte_count;
}

//---------------------------------------------------------------------------
//
//	Data reception handshake
//
//---------------------------------------------------------------------------
int GPIOBUS::ReceiveHandShake(uint8_t *buf, int count)
{
    GPIO_FUNCTION_TRACE
    int i;
    const uint8_t* const receive_start = buf;
    const char* target_error = nullptr;
    const char* initiator_error = nullptr;
    phase_t initiator_expected_phase = phase_t::busfree;
    bool initiator_byte_completed = false;

    int early_ack_count = 0;
    int first_early_ack = -1;

    struct BusSnapshot {
        uint32_t raw = 0;
        uint32_t time = 0;
        bool req = false;
        bool ack = false;
        bool bsy = false;
        bool sel = false;
        bool atn = false;
        bool rst = false;
        bool msg = false;
        bool cd = false;
        bool io = false;
    };
    const auto capture = [&]() {
        BusSnapshot snapshot;
        snapshot.time = SysTimer::GetTimerLow();
        snapshot.raw = Acquire();
        snapshot.req = GetREQ();
        snapshot.ack = GetACK();
        snapshot.bsy = GetBSY();
        snapshot.sel = GetSEL();
        snapshot.atn = GetATN();
        snapshot.rst = GetRST();
        snapshot.msg = GetMSG();
        snapshot.cd = GetCD();
        // GetIO() changes the data direction in initiator mode.
        // Inspect the cached signal without modifying the bus.
        snapshot.io = GetSignal(PIN_IO);
        return snapshot;
    };

    BusSnapshot entry, first_request, final_request, failure;
    bool first_request_recorded = false;
    bool final_request_recorded = false;
    bool failure_recorded = false;
    // -1: probe unavailable, 0: no event latched, 1: event latched.
    int penultimate_ack_edge = -1;
    int final_ack_edge = -1;

    struct TailSample {
        uint32_t raw_at_ack = 0;
        bool ack_seen = false;
        int stored = -1;
        int parity_at_sample = -1;
        bool ack_at_sample = false;
    };
    TailSample tail[2];

    DisableIRQ();

    if (actmode == mode_e::TARGET) {
        entry = capture();

        // The first request must not begin with a previous ACK outstanding.
        i = 0;
        if (entry.ack && !WaitACK(OFF)) {
            failure = capture();
            failure_recorded = true;
            target_error = "ACK remained asserted before first REQ";
        }

        // A/B test: restore the upstream DATA OUT pacing (no added
        // delay before REQ). Other receive phases retain their current timing.
        constexpr uint32_t receive_inter_byte_delay_us = 5;
        const bool data_out = !entry.msg && !entry.cd && !entry.io;

        for (; !target_error && i < count; i++) {
            if (!data_out) {
                SysTimer::SleepUsec(receive_inter_byte_delay_us);
            }

            // Keep the final two handshakes of a 512-byte DATA OUT
            // transfer free of the diagnostic edge-latch overhead.
            TailSample* const sample =
                data_out && count == 512 && i >= count - 2 ? &tail[i - (count - 2)] : nullptr;
            const bool probe_armed = !sample && data_out && count >= 2 &&
                i >= count - 2 && BeginAckEdgeProbe();

            SetREQ(ON);

            // Record the actual GPIO state at the first and final request.
            // No logging from within the IRQ-disabled region.
            if (i == 0) {
                first_request = capture();
                first_request_recorded = true;
            }
            if (i == count - 1 && !sample) {
                final_request = capture();
                final_request_recorded = true;
            }

            const bool ack_asserted = WaitACK(ON);
            if (ack_asserted && sample) {
                sample->raw_at_ack = last_wait_gpio_sample;
                sample->ack_seen = true;
            }
            if (probe_armed) {
                const int detected = EndAckEdgeProbe() ? 1 : 0;
                if (i == count - 2) {
                    penultimate_ack_edge = detected;
                } else {
                    final_ack_edge = detected;
                }
            }
            if (!ack_asserted) {
                failure = capture();
                failure_recorded = true;
                SetREQ(OFF);
                target_error = failure.rst ? "Reset during ACK wait" :
                                             "ACK was not asserted";
                break;
            }

            // Restore the upstream bus settling delay in DATA OUT only.
            if (data_out) {
                SysTimer::SleepNsec(SCSI_DELAY_BUS_SETTLE_DELAY_NS);
            } else {
                SysTimer::SleepUsec(2);
            }
            *buf = GetDAT();
            if (sample) {
                sample->stored = *buf;
                sample->parity_at_sample = GetSignal(PIN_DP) ? 1 : 0;
                sample->ack_at_sample = GetACK();
            }

            if (!GetACK() && GetREQ()) {
                if (early_ack_count == 0) {
                    first_early_ack = i;
                }
                early_ack_count++;
            }

            SetREQ(OFF);

            if (!WaitACK(OFF)) {
                failure = capture();
                failure_recorded = true;
                target_error = failure.rst ? "Reset during ACK release" :
                                             "ACK remained asserted";
                break;
            }

            buf++;
        }
    } else {
        Acquire();
        phase_t phase = GetPhase();
        initiator_expected_phase = phase;

        for (i = 0; i < count; i++) {
            bool ret = WaitREQ(ON);

            if (!ret) {
                failure = capture();
                initiator_error = failure.rst ? "Reset waiting for REQ assertion" :
                                                "REQ assertion wait failed";
                break;
            }

            Acquire();
            if (GetPhase() != phase) {
                failure = capture();
                initiator_error = "Phase changed before ACK";
                break;
            }

            SysTimer::SleepNsec(SCSI_DELAY_BUS_SETTLE_DELAY_NS);

            *buf = GetDAT();

            SetACK(ON);

            ret = WaitREQ(OFF);
            if (!ret) {
                // Capture the bus before releasing ACK on the error path.
                failure = capture();
                SetACK(OFF);
                initiator_error = failure.rst ? "Reset waiting for REQ release" :
                                                "REQ release wait failed";
                break;
            }

            SetACK(OFF);

            Acquire();
            if (GetPhase() != phase) {
                failure = capture();
                initiator_error = "Phase changed after completed byte handshake";
                initiator_byte_completed = true;
                break;
            }

            buf++;
        }
    }

    EnableIRQ();

    // Include successful transfers: a complete byte count alone cannot
    // establish data integrity. Never alter the data based on this probe.
    if (actmode == mode_e::TARGET && !entry.msg && !entry.cd && !entry.io && count == 512) {
        for (int j = 0; j < 2; ++j) {
            const auto& sample = tail[j];
            int at_ack = -1;
            int parity_at_ack = -1;
            if (sample.ack_seen) {
                at_ack = 0;
                const auto& pins = GetConnectionProfile().pins.data;
                for (int bit = 0; bit < 8; ++bit) {
                    at_ack |= static_cast<int>((sample.raw_at_ack >> pins[bit]) & 1U) << bit;
                }
                parity_at_ack = static_cast<int>((sample.raw_at_ack >> pins[8]) & 1U);
            }
            spdlog::info(
                "RX512 tail byte {}: at ACK={:02x}, parity={}, stored={:02x}, parity={}, "
                "ACK at sample={}, edge={}, completed={}",
                510 + j, at_ack, parity_at_ack, sample.stored,
                sample.parity_at_sample, sample.ack_at_sample,
                j == 0 ? penultimate_ack_edge : final_ack_edge, i);
        }
        spdlog::info("RX512 tail premature ACK releases: {}, first at byte {}",
            early_ack_count, first_early_ack);
    }

    if (target_error) {
        spdlog::warn(
            "Target receive handshake failed at byte {} of {}: {}",
            i, count, target_error);

        spdlog::warn(
            "Premature ACK releases: {}, first at byte {}",
            early_ack_count, first_early_ack);

        spdlog::warn(
            "ACK falling-edge latch: penultimate={}, final={} "
            "(-1=unavailable, 0=no event, 1=event detected)",
            penultimate_ack_edge, final_ack_edge);

        const auto log_snapshot = [&](const char* label, const BusSnapshot& snapshot) {
            spdlog::warn(
                "Target receive {}: t={}us, REQ={}, ACK={}, BSY={}, ATN={}, "
                "RST={}, MSG={}, CD={}, IO={}, GPIO=0x{:08x}",
                label, static_cast<uint32_t>(snapshot.time - entry.time),
                snapshot.req, snapshot.ack, snapshot.bsy, snapshot.atn,
                snapshot.rst, snapshot.msg, snapshot.cd, snapshot.io, snapshot.raw);
        };
        log_snapshot("entry", entry);
        if (first_request_recorded) {
            log_snapshot("first REQ", first_request);
        }
        if (final_request_recorded) {
            log_snapshot("final REQ", final_request);
        }
        if (failure_recorded) {
            log_snapshot("failure before cleanup", failure);
        }

        // Diagnostic only: dump completed handshakes for failed 512-byte
        // DATA OUT transfers. Never include the unacknowledged byte or
        // stale buffer contents. IRQs are already enabled at this point.
        if (!entry.msg && !entry.cd && !entry.io && count == 512) {
            spdlog::warn("Target receive data: {} of {} completed bytes", i, count);
            constexpr char hex[] = "0123456789abcdef";
            for (int offset = 0; offset < i; offset += 16) {
                char row[16 * 3] = {};
                int pos = 0;
                for (int j = offset; j < i && j < offset + 16; ++j) {
                    if (pos != 0) {
                        row[pos++] = ' ';
                    }
                    const uint8_t value = receive_start[j];
                    row[pos++] = hex[value >> 4];
                    row[pos++] = hex[value & 0x0f];
                }
                spdlog::warn("RX512 {:04x}: {}", offset, row);
            }
        }
    }

    if (initiator_error) {
        const auto actual_phase = failure.sel ? phase_t::selection :
            !failure.bsy ? phase_t::busfree :
            BUS::GetPhase((failure.msg ? 4 : 0) | (failure.cd ? 2 : 0) |
                          (failure.io ? 1 : 0));

        // Variable-length INQUIRY and REQUEST SENSE responses can normally
        // end early. Log their phase transitions at debug level, but retain
        // warnings for waits that fail and incomplete bulk data transfers.
        const bool phase_changed = actual_phase != initiator_expected_phase;
        const bool short_phase_transition =
            (count < 512 || (initiator_byte_completed && i == count - 1)) &&
            phase_changed &&
            (initiator_byte_completed ||
             string_view(initiator_error) == "Phase changed before ACK");

        const auto level = short_phase_transition ? spdlog::level::debug :
                                                   spdlog::level::warn;
        spdlog::log(level,
            "Initiator receive stopped at byte {} of {}: {}; "
            "byte handshake completed={}, expected phase={}, sampled phase={}, "
            "t={}us, REQ={}, ACK={}, BSY={}, SEL={}, ATN={}, RST={}, "
            "MSG={}, CD={}, IO={}, GPIO=0x{:08x}",
            i, count, initiator_error, initiator_byte_completed,
            BUS::GetPhaseStrRaw(initiator_expected_phase),
            BUS::GetPhaseStrRaw(actual_phase), failure.time,
            failure.req, failure.ack, failure.bsy, failure.sel, failure.atn,
            failure.rst, failure.msg, failure.cd, failure.io, failure.raw);
    }

    return i;
}

//---------------------------------------------------------------------------
//
//	Data transmission handshake
//
//---------------------------------------------------------------------------
int GPIOBUS::SendHandShake(uint8_t *buf, int count, int delay_after_bytes)
{
    GPIO_FUNCTION_TRACE
    int i;
    const char* target_error = nullptr;

    // Disable IRQs
    DisableIRQ();

    if (actmode == mode_e::TARGET) {
        for (i = 0; i < count; i++) {
            if (i == delay_after_bytes) {
                spdlog::trace("DELAYING for " + to_string(SCSI_DELAY_SEND_DATA_DAYNAPORT_NS) + " ns after " +
                		to_string(delay_after_bytes) + " bytes");
                EnableIRQ();
                const timespec ts = { .tv_sec = 0, .tv_nsec = SCSI_DELAY_SEND_DATA_DAYNAPORT_NS};
                nanosleep(&ts, nullptr);
                DisableIRQ();
            }

            // Wait for the previous ACK to clear
            bool ret = WaitACK(OFF);

            if (!ret) {
                target_error = "ACK remained asserted";
                break;
            }

            // Set the DATA signals and allow them to settle
            SetDAT(*buf);
            SysTimer::SleepUsec(2);
           
            // Assert REQ
            SetREQ(ON);

            // Wait for ACK
            ret = WaitACK(ON);

            // Always release REQ, including on a failed assertion wait.
            SetREQ(OFF);
            if (!ret) {
                target_error = "ACK was not asserted";
                break;
            }

            // Advance the data buffer pointer to receive the next byte
            buf++;
        }

        // The final byte is complete only once ACK has been released.
        if (!target_error && count > 0 && !WaitACK(OFF)) {
            target_error = "Final ACK remained asserted";
            --i;
        }
    } else {
        // Get Phase
        Acquire();
        phase_t phase = GetPhase();

        for (i = 0; i < count; i++) {
            // Set the DATA signals
            SetDAT(*buf);

            // Wait for REQ to be asserted
            bool ret = WaitREQ(ON);

            // Check for timeout waiting for REQ to be asserted
            if (!ret) {
                break;
            }

           	// Signal the last MESSAGE OUT byte
            if (phase == phase_t::msgout && i == count - 1) {
            	SetATN(false);
            }

            // Phase error
            Acquire();
            if (GetPhase() != phase) {
                break;
            }

            // Already waiting for REQ assertion

            // Allow the outgoing data and parity signals to settle
            SysTimer::SleepUsec(2);

            // Assert the ACK signal
            SetACK(ON);

            // Wait for REQ to clear
            ret = WaitREQ(OFF);

            // Clear the ACK signal
            SetACK(OFF);

            // Check for timeout waiting for REQ to clear
            if (!ret) {
                break;
            }

            // Advance the data buffer pointer to receive the next byte
            buf++;
        }
    }

    // Re-enable IRQ
    EnableIRQ();

    if (target_error) {
        spdlog::warn("Target handshake failed at byte {} of {}: {}",
            i, count, target_error);
    }

    // Return number of transmissions
    return i;
}

//---------------------------------------------------------------------------
//
//	SEL signal event polling
//
//---------------------------------------------------------------------------
bool GPIOBUS::PollSelectEvent()
{
#ifndef USE_SEL_EVENT_ENABLE
    return false;
#else
    GPIO_FUNCTION_TRACE
    errno = 0;

    if (epoll_event epev; epoll_wait(epfd, &epev, 1, -1) <= 0) {
        spdlog::warn("epoll_wait failed");
        return false;
    }

    if (gpioevent_data gpev; read(selevreq.fd, &gpev, sizeof(gpev)) < 0) {
        spdlog::warn("read failed");
        return false;
    }

    return true;
#endif
}

bool GPIOBUS::WaitSignal(int pin, bool ast)
{
    const auto timeout =
        (actmode == mode_e::INITIATOR && pin == PIN_REQ && ast == ON)
            ? chrono::seconds(30)
            : chrono::seconds(3);

    const auto deadline =
        chrono::steady_clock::now() + timeout;

    const int polls_per_check =
        actmode == mode_e::TARGET ? 32 : 1;

    do {
        for (int i = 0; i < polls_per_check; i++) {
            const uint32_t raw = Acquire();

            if (GetSignal(pin) == ast) {
                last_wait_gpio_sample = raw;
                return true;
            }

            if (GetRST()) {
                return false;
            }
        }
    } while (chrono::steady_clock::now() < deadline);

    return false;
}
