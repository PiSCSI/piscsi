//---------------------------------------------------------------------------
//
// SCSI Target Emulator PiSCSI
// for Raspberry Pi
//
// Powered by XM6 TypeG Technology.
// Copyright (C) 2016-2020 GIMONS
// Copyright (C) 2022 akuker
// Copyright (C) 2022-2023 Uwe Seimet
//
//---------------------------------------------------------------------------

// TODO Evaluate CHECK CONDITION after sending a command
// TODO Send IDENTIFY message in order to support LUNS > 7
// TODO Get rid of some fields in favor of method arguments

#include "scsidump/scsidump_core.h"
#include "hal/gpiobus_factory.h"
#include "hal/systimer.h"
#include "controllers/controller_manager.h"
#include "shared/piscsi_exceptions.h"
#include "shared/piscsi_util.h"
#include <spdlog/spdlog.h>
#include <filesystem>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <limits>
#include <algorithm>
#include <sstream>
#include <unistd.h>

using namespace std;
using namespace filesystem;
using namespace spdlog;
using namespace scsi_defs;
using namespace piscsi_util;

void ScsiDump::CleanUp()
{
    if (bus != nullptr) {
        bus->Cleanup();
    }
}

void ScsiDump::TerminationHandler(int)
{
    CleanUp();

	// Process will terminate automatically
}

bool ScsiDump::Banner(span<char *> args) const
{
    cout << piscsi_util::Banner("(Hard Disk Dump/Restore Utility)");

    if (args.size() < 2 || string(args[1]) == "-h" || string(args[1]) == "--help") {
		cout << "Usage: " << args[0] << " [-C CONNECT_TYPE] -t ID[:LUN] [-i BID] -f FILE\n"
				<< " ID is the target device ID (0-" << (ControllerManager::GetScsiIdMax() - 1) << ").\n"
				<< " LUN is the optional target device LUN (0-" << (ControllerManager::GetScsiLunMax() -1 ) << ")."
				<< " Default is 0.\n"
				<< " BID is the PiSCSI board ID (0-7). Default is 7.\n"
				<< " CONNECT_TYPE is FULLSPEC, STANDARD, or GAMERNIUM; FULLSPEC is the default.\n"
				<< " FILE is the dump file path.\n\n"
				<< "See the scsidump man page for all supported parameters\n"
				<< flush;

        return false;
    }

    return true;
}

bool ScsiDump::Init() const
{
	// Signal handler for cleaning up
	struct sigaction termination_handler;
	termination_handler.sa_handler = TerminationHandler;
	sigemptyset(&termination_handler.sa_mask);
	termination_handler.sa_flags = 0;
	sigaction(SIGTERM, &termination_handler, nullptr);
	signal(SIGPIPE, SIG_IGN);

    bus = GPIOBUS_Factory::Create(BUS::mode_e::INITIATOR);

    return bus != nullptr;
}

void ScsiDump::ParseArguments(span<char *> args)
{
    int opt;

    int buffer_size = DEFAULT_BUFFER_SIZE;

    opterr = 0;
    while ((opt = getopt(static_cast<int>(args.size()), args.data(), "i:f:o:s:t:rvpIS")) != -1) {
        switch (opt) {
        case 'i':
            if (!GetAsUnsignedInt(optarg, initiator_id) || initiator_id > 7) {
                throw parser_exception("Invalid PiSCSI board ID " + to_string(initiator_id) + " (0-7)");
            }
            break;

        case 'f':
            filename = optarg;
            break;

        case 'I':
        	inquiry = true;
        	break;

        case 's':
            if (!GetAsUnsignedInt(optarg, buffer_size) || buffer_size < MINIMUM_BUFFER_SIZE) {
                throw parser_exception("Buffer size must be at least " + to_string(MINIMUM_BUFFER_SIZE / 1024) + " KiB");
            }

            break;

        case 'o':
            start_sector = static_cast<uint64_t>(strtoull(optarg, NULL, 0));
            break;

        case 'S':
        	scan_bus = true;
        	break;

        case 't':
            if (const string error = ProcessId(optarg, target_id, target_lun); !error.empty()) {
                throw parser_exception(error);
            }
            break;

        case 'v':
            set_level(level::debug);
            break;

        case 'r':
            restore = true;
            break;

        case 'p':
            properties_file = true;
            break;

        default:
            break;
        }
    }

    if (!scan_bus && !inquiry && filename.empty()) {
        throw parser_exception("Missing filename");
    }

    if (!scan_bus && target_id == -1) {
    	throw parser_exception("Missing target ID");
    }

    if (target_id == initiator_id) {
        throw parser_exception("Target ID and PiSCSI board ID must not be identical");
    }

    if (target_lun == -1) {
    	target_lun = 0;
    }

    if (scan_bus) {
    	inquiry = false;
    }

    buffer = vector<uint8_t>(buffer_size);
}

void ScsiDump::WaitForPhase(phase_t phase) const
{
    spdlog::debug(string("Waiting for ") + BUS::GetPhaseStrRaw(phase) + " phase");

    // Wait up to 30 seconds for the requested phase.
    const uint32_t now = SysTimer::GetTimerLow();
    while ((SysTimer::GetTimerLow() - now) < 30'000'000) {
        bus->Acquire();

        if (bus->GetREQ()) {
            const auto actual_phase = bus->GetPhase();

            if (actual_phase == phase) {
                return;
            }

            if (actual_phase == phase_t::status &&
                phase != phase_t::msgin) {

                uint8_t status = 0;

                if (bus->ReceiveHandShake(&status, 1) == 1) {
                    spdlog::error("Unexpected SCSI status: 0x{:02x}", status);
                    MessageIn();
                }

                BusFree();

                throw phase_exception("Unexpected STATUS phase");
            }
        }
    }

    // Capture a fresh bus snapshot before the caller releases the bus.
    const uint32_t raw = bus->Acquire();
    const auto actual_phase = bus->GetPhase();
    spdlog::error(
        "Phase timeout: expected={}, actual={}, REQ={}, ACK={}, BSY={}, SEL={}, "
        "MSG={}, CD={}, IO={}, ATN={}, RST={}, GPIO=0x{:08x}",
        BUS::GetPhaseStrRaw(phase), BUS::GetPhaseStrRaw(actual_phase),
        bus->GetREQ(), bus->GetACK(), bus->GetBSY(), bus->GetSEL(),
        bus->GetMSG(), bus->GetCD(), bus->GetIO(), bus->GetATN(),
        bus->GetRST(), raw);

    throw phase_exception(
        "Expected " + string(BUS::GetPhaseStrRaw(phase)) +
        " phase, actual phase is " +
        string(BUS::GetPhaseStrRaw(actual_phase)));
}

void ScsiDump::Selection() const
{
    // Wait for the SCSI bus to become free
    const auto deadline = chrono::steady_clock::now() + chrono::seconds(3);

    while (true) {
        bus->Acquire();

        if (!bus->GetBSY() && !bus->GetSEL()) {
            break;
        }

        if (chrono::steady_clock::now() >= deadline) {
            throw phase_exception("BUS FREE timeout");
        }
    }

    // Allow the bus to settle after BUS FREE before selecting a target.
    const timespec settle = {.tv_sec = 0, .tv_nsec = 1000000};
    nanosleep(&settle, nullptr);

    // Set initiator and target ID
    auto data = static_cast<byte>(1 << initiator_id);
    data |= static_cast<byte>(1 << target_id);
    bus->SetDAT(static_cast<uint8_t>(data));

    bus->SetSEL(true);

    WaitForBusy();

    bus->SetSEL(false);
}

void ScsiDump::Command(scsi_command cmd, vector<uint8_t>& cdb) const
{
    spdlog::debug("Executing " + command_mapping.find(cmd)->second.second);

    Selection();

    WaitForPhase(phase_t::command);

    cdb[0] = static_cast<uint8_t>(cmd);
    cdb[1] = static_cast<uint8_t>(static_cast<byte>(cdb[1]) | static_cast<byte>(target_lun << 5));
    const int sent = bus->SendHandShake(
        cdb.data(), static_cast<int>(cdb.size()), BUS::SEND_NO_DELAY);
    if (sent != static_cast<int>(cdb.size())) {
        spdlog::error("Command handshake incomplete: sent {} of {} CDB bytes",
                      sent, cdb.size());
        BusFree();

        throw phase_exception(command_mapping.find(cmd)->second.second + string(" failed"));
    }
}

void ScsiDump::DataIn(int length, bool exact_length)
{
    WaitForPhase(phase_t::datain);

    const int received = bus->ReceiveHandShake(buffer.data(), length);

    if (received <= 0 || (exact_length && received != length)) {
        throw phase_exception(
            "DATA IN incomplete: received " +
            to_string(received) + " of " +
            to_string(length) + " bytes");
    }
}

void ScsiDump::DataOut(int length)
{
    WaitForPhase(phase_t::dataout);

    const int sent = bus->SendHandShake(
        buffer.data(), length, BUS::SEND_NO_DELAY);

    if (sent != length) {
        throw phase_exception(
            "DATA OUT incomplete: sent " +
            to_string(sent) + " of " +
            to_string(length) + " bytes");
    }
}

void ScsiDump::Status() const
{
    WaitForPhase(phase_t::status);

    array<uint8_t, 256> buf{};

    if (bus->ReceiveHandShake(buf.data(), 1) != 1) {
        throw phase_exception("STATUS failed");
    }

    spdlog::debug("SCSI status: 0x{:02x}", buf[0]);
}

void ScsiDump::MessageIn() const
{
    WaitForPhase(phase_t::msgin);

    array<uint8_t, 256> buf{};

    if (bus->ReceiveHandShake(buf.data(), 1) != 1) {
        throw phase_exception("MESSAGE IN failed");
    }

    spdlog::debug("SCSI message: 0x{:02x}", buf[0]);
}

void ScsiDump::BusFree() const
{
    bus->Reset();
}

void ScsiDump::TestUnitReady() const
{
    vector<uint8_t> cdb(6);
    Command(scsi_command::eCmdTestUnitReady, cdb);

    Status();

    MessageIn();

    BusFree();
}

void ScsiDump::RequestSense()
{
    vector<uint8_t> cdb(6);
    cdb[4] = 0xff;
    Command(scsi_command::eCmdRequestSense, cdb);

    DataIn(255, false);

    spdlog::debug("Sense: response={:02x}, key={:02x}, ASC={:02x}, ASCQ={:02x}",
        buffer[0], buffer[2] & 0x0f, buffer[12], buffer[13]);

    Status();

    MessageIn();

    BusFree();
}

void ScsiDump::Inquiry()
{
    vector<uint8_t> cdb(6);
    cdb[4] = 36;

    try {
        Command(scsi_command::eCmdInquiry, cdb);
        DataIn(36, false);
        Status();
        MessageIn();
        BusFree();
    }
    catch (const phase_exception& e) {
        BusFree();

        spdlog::warn("INQUIRY failed: {}", e.what());
        spdlog::debug("Requesting sense data");

        RequestSense();

        throw;
    }
}

pair<uint64_t, uint32_t> ScsiDump::ReadCapacity()
{
    vector<uint8_t> cdb(10);
    Command(scsi_command::eCmdReadCapacity10, cdb);

    DataIn(8);

    Status();

    MessageIn();

    BusFree();

    uint64_t capacity = (static_cast<uint32_t>(buffer[0]) << 24) | (static_cast<uint32_t>(buffer[1]) << 16) |
                        (static_cast<uint32_t>(buffer[2]) << 8) | static_cast<uint32_t>(buffer[3]);

    int sector_size_offset = 4;

    if (static_cast<int32_t>(capacity) == -1) {
        cdb.resize(16);
        // READ CAPACITY(16), not READ LONG(16)
        cdb[1] = 0x10;
        Command(scsi_command::eCmdReadCapacity16_ReadLong16, cdb);

        DataIn(14);

        Status();

        MessageIn();

        BusFree();

        capacity = (static_cast<uint64_t>(buffer[0]) << 56) | (static_cast<uint64_t>(buffer[1]) << 48) |
                   (static_cast<uint64_t>(buffer[2]) << 40) | (static_cast<uint64_t>(buffer[3]) << 32) |
                   (static_cast<uint64_t>(buffer[4]) << 24) | (static_cast<uint64_t>(buffer[5]) << 16) |
                   (static_cast<uint64_t>(buffer[6]) << 8) | static_cast<uint64_t>(buffer[7]);

        sector_size_offset = 8;
    }

    const uint32_t sector_size = (static_cast<uint32_t>(buffer[sector_size_offset]) << 24) |
                                 (static_cast<uint32_t>(buffer[sector_size_offset + 1]) << 16) |
                                 (static_cast<uint32_t>(buffer[sector_size_offset + 2]) << 8) |
                                 static_cast<uint32_t>(buffer[sector_size_offset + 3]);

    return { capacity + 1, sector_size };
}

void ScsiDump::Read10(uint32_t bstart, uint32_t blength, uint32_t length)
{
    vector<uint8_t> cdb(10);
    cdb[2] = (uint8_t)(bstart >> 24);
    cdb[3] = (uint8_t)(bstart >> 16);
    cdb[4] = (uint8_t)(bstart >> 8);
    cdb[5] = (uint8_t)bstart;
    cdb[7] = (uint8_t)(blength >> 8);
    cdb[8] = (uint8_t)blength;
    const char* stage = "COMMAND";
    bool command_completed = false;
    try {
        Command(scsi_command::eCmdRead10, cdb);
        command_completed = true;

        stage = "DATA IN";
        DataIn(length);

        stage = "STATUS";
        Status();

        stage = "MESSAGE IN";
        MessageIn();

        stage = "BUS FREE";
        BusFree();
    } catch (const phase_exception&) {
        ostringstream bytes;
        bytes << hex << setfill('0');
        for (uint8_t value : cdb) {
            bytes << setw(2) << static_cast<unsigned int>(value) << ' ';
        }
        spdlog::error(
            "READ(10) failed: LBA={}, blocks={}, bytes={}, stage={}, "
            "command handshake complete={}, CDB=[{}]",
            bstart, blength, length, stage, command_completed, bytes.str());
        throw;
    }
}

void ScsiDump::Write10(uint32_t bstart, uint32_t blength, uint32_t length)
{
    vector<uint8_t> cdb(10);
    cdb[2] = (uint8_t)(bstart >> 24);
    cdb[3] = (uint8_t)(bstart >> 16);
    cdb[4] = (uint8_t)(bstart >> 8);
    cdb[5] = (uint8_t)bstart;
    cdb[7] = (uint8_t)(blength >> 8);
    cdb[8] = (uint8_t)blength;
    Command(scsi_command::eCmdWrite10, cdb);

    DataOut(length);

    Status();

    MessageIn();

    BusFree();
}

void ScsiDump::WaitForBusy() const
{
    // Wait for busy for up to 2 s
    int count = 10000;
    do {
        // Wait 20 ms
        const timespec ts = {.tv_sec = 0, .tv_nsec = 20 * 1000};
        nanosleep(&ts, nullptr);
        bus->Acquire();
        if (bus->GetBSY()) {
            break;
        }
    } while (count--);

    // Success if the target is busy
    if (!bus->GetBSY()) {
    	throw phase_exception("SELECTION failed");
    }
}

int ScsiDump::run(span<char *> args)
{
    if (!Banner(args)) {
        return EXIT_SUCCESS;
    }

    try {
        ParseArguments(args);
    }
    catch (const parser_exception& e) {
        cerr << "Error: " << e.what() << endl;
        return EXIT_FAILURE;
    }

    if (getuid()) {
    	cerr << "Error: GPIO bus access requires root permissions. Are you running as root?" << endl;
        return EXIT_FAILURE;
    }

#ifndef USE_SEL_EVENT_ENABLE
    cerr << "Error: No PiSCSI hardware support" << endl;
    return EXIT_FAILURE;
#endif

    if (!Init()) {
		cerr << "Error: Can't initialize bus" << endl;
        return EXIT_FAILURE;
    }

    try {
    	if (scan_bus) {
    		ScanBus();
    	}
    	else if (inquiry) {
    		DisplayBoardId();

    		inquiry_info_t inq_info;
    		DisplayInquiry(inq_info, false);
    	}
    	else {
    		DumpRestore();
    	}
    }
    catch (const phase_exception& e) {
    	cerr << "Error: " << e.what() << endl;

    	CleanUp();

    	return EXIT_FAILURE;
    }

    CleanUp();

    return EXIT_SUCCESS;
}

void ScsiDump::DisplayBoardId() const
{
    cout << DIVIDER << "\nPiSCSI board ID is " << initiator_id << "\n";
}

void ScsiDump::ScanBus()
{
    DisplayBoardId();

	for (target_id = 0; target_id < ControllerManager::GetScsiIdMax(); target_id++) {
		if (initiator_id == target_id) {
			continue;
		}

		for (target_lun = 0; target_lun < 8; target_lun++) {
			inquiry_info_t inq_info;
			try {
				DisplayInquiry(inq_info, false);
			}
			catch(const phase_exception&) {
				BusFree();
				// Continue with next ID if there is no LUN 0
				if (!target_lun) {
					break;
				}
			}
		}
	}
}

bool ScsiDump::DisplayInquiry(ScsiDump::inquiry_info_t& inq_info, bool check_type)
{
    // Assert RST for 1 ms
    bus->SetRST(true);
    const timespec ts = {.tv_sec = 0, .tv_nsec = 1000 * 1000};
    nanosleep(&ts, nullptr);
    bus->SetRST(false);

    // Allow the SCSI target to recover after reset
    const timespec recovery = {.tv_sec = 0, .tv_nsec = 250 * 1000 * 1000};
    nanosleep(&recovery, nullptr);

    cout << DIVIDER << "\nTarget device is " << target_id << ":" << target_lun << "\n" << flush;

    Inquiry();

    const auto type = static_cast<byte>(buffer[0]);
    if ((type & byte{0x1f}) == byte{0x1f}) {
    	// Requested LUN is not available
    	return false;
    }

    array<char, 17> str = {};
    memcpy(str.data(), &buffer[8], 8);
    inq_info.vendor = string(str.data());
    cout << "Vendor:      " << inq_info.vendor << "\n";

    str.fill(0);
    memcpy(str.data(), &buffer[16], 16);
    inq_info.product = string(str.data());
    cout << "Product:     " << inq_info.product << "\n";

    str.fill(0);
    memcpy(str.data(), &buffer[32], 4);
    inq_info.revision = string(str.data());
    cout << "Revision:    " << inq_info.revision << "\n" << flush;

    if (const auto& t = DEVICE_TYPES.find(type & byte{0x1f}); t != DEVICE_TYPES.end()) {
    	cout << "Device Type: " << (*t).second << "\n";
    }
    else {
    	cout << "Device Type: Unknown\n";
    }

    cout << "Removable:   " << (((static_cast<byte>(buffer[1]) & byte{0x80}) == byte{0x80}) ? "Yes" : "No") << "\n";

    if (check_type && type != static_cast<byte>(device_type::direct_access) &&
    		type != static_cast<byte>(device_type::cd_rom) && type != static_cast<byte>(device_type::optical_memory)) {
    	cerr << "Invalid device type, supported types for dump/restore are DIRECT ACCESS, CD-ROM/DVD/BD and OPTICAL MEMORY" << endl;
    	return false;
    }

    return true;
}

int ScsiDump::DumpRestore()
{
	inquiry_info_t inq_info;
    if (!GetDeviceInfo(inq_info)) {
    	return EXIT_FAILURE;
    }

    const uint64_t sector_size = inq_info.sector_size;
    const uint64_t capacity = inq_info.capacity;
    if (!sector_size || !capacity || buffer.size() < sector_size ||
        buffer.size() % sector_size != 0) {
        throw parser_exception("Invalid sector size, capacity or transfer buffer size");
    }
    const uint64_t blocks_per_transfer = buffer.size() / sector_size;
    if (blocks_per_transfer > 65535 ||
        buffer.size() > static_cast<uint64_t>(numeric_limits<int>::max()) ||
        capacity > static_cast<uint64_t>(numeric_limits<uint32_t>::max()) + 1 ||
        capacity > static_cast<uint64_t>(numeric_limits<streamoff>::max()) / sector_size) {
        throw parser_exception("Capacity or buffer exceeds READ/WRITE(10) limits");
    }
    if (start_sector > capacity) {
        throw parser_exception("Start sector is beyond the device capacity");
    }
    if (start_sector % blocks_per_transfer != 0 && start_sector != capacity) {
        throw parser_exception("Start sector must be a multiple of " +
            to_string(blocks_per_transfer) + " (= bufsize / sectsize)");
    }

    const uint64_t total_bytes = capacity * sector_size;
    const uint64_t start_byte = start_sector * sector_size;
    fstream fs;

    if (restore) {
        fs.open(filename, ios::in | ios::binary);
    } else {
        if (start_sector == 0) {
            // Create a missing file without truncating an existing one.
            ofstream create(filename, ios::out | ios::binary | ios::app);
            if (!create) {
                throw parser_exception("Can't create image file '" + filename + "'");
            }
            create.close();
            if (!create) {
                throw parser_exception("Can't close image file '" + filename + "'");
            }
        }
        // Never append unconditionally: the actual file length must match -o.
        fs.open(filename, ios::in | ios::out | ios::binary);
    }
    if (!fs) {
        throw parser_exception("Can't open image file '" + filename + "'");
    }

    fs.seekg(0, ios::end);
    const auto end_pos = fs.tellg();
    if (!fs || end_pos == streampos(-1)) {
        throw parser_exception("Can't determine image file size");
    }
    const uint64_t size = static_cast<uint64_t>(static_cast<streamoff>(end_pos));

    if (restore) {
        cout << "Starting restore\n";
        cout << "Restore file size: " << size << " bytes\n";
        if (size < total_bytes) {
            throw parser_exception("File size is smaller than disk size");
        }
        if (size > total_bytes) {
            cout << "WARNING: File size is larger than disk size\n" << flush;
        }
        fs.seekg(static_cast<streamoff>(start_byte));
    } else {
        if (size != start_byte) {
            throw parser_exception("Resume offset does not match image length: expected " +
                to_string(start_byte) + " bytes, found " + to_string(size) +
                " bytes. Existing image left unchanged.");
        }
        fs.seekp(static_cast<streamoff>(start_byte));
        cout << "Starting dump at LBA " << start_sector << "\n" << flush;
    }
    if (!fs) {
        throw parser_exception("Can't seek to requested image offset");
    }

    const auto start_time = chrono::steady_clock::now();
    for (uint64_t lba = start_sector; lba < capacity;) {
        const auto blocks = static_cast<uint32_t>(min(blocks_per_transfer, capacity - lba));
        const auto bytes = static_cast<uint32_t>(blocks * sector_size);
        if (restore) {
            fs.read(reinterpret_cast<char*>(buffer.data()), bytes);
            if (!fs) {
                throw parser_exception("File read failed");
            }
            Write10(static_cast<uint32_t>(lba), blocks, bytes);
        } else {
            Read10(static_cast<uint32_t>(lba), blocks, bytes);
            fs.write(reinterpret_cast<const char*>(buffer.data()), bytes);
            if (!fs) {
                throw parser_exception("File write failed");
            }
        }
        lba += blocks;
        cout << lba * 100 / capacity << "% (" << lba << "/" << capacity << ")\n" << flush;
    }

    if (!restore) {
        fs.flush();
        if (!fs) {
            throw parser_exception("Image flush failed");
        }
        fs.seekp(0, ios::end);
        if (!fs || fs.tellp() != streampos(static_cast<streamoff>(total_bytes))) {
            throw parser_exception("Final image size does not match device capacity");
        }
    }
    fs.close();
    if (!fs) {
        throw parser_exception("Image close failed");
    }

    const auto elapsed = chrono::duration<double>(chrono::steady_clock::now() - start_time).count();
    const uint64_t transferred = total_bytes - start_byte;
    const auto rate = elapsed > 0 ? static_cast<uint64_t>(transferred / elapsed) : 0;
    const auto duration = static_cast<uint64_t>(elapsed);
    cout << DIVIDER << "\n";
    cout << "Transferred: " << transferred << " bytes [" << transferred / 1024 / 1024 << " MiB]\n";
    cout << "Device size: " << total_bytes << " bytes\n";
    cout << "Total time: " << duration << " seconds (" << duration / 60 << " minutes)\n";
    cout << "Average transfer rate: " << rate << " bytes per second (" << rate / 1024 << " KiB per second)\n";
    cout << DIVIDER << "\n";

    if (properties_file && !restore) {
        inq_info.GeneratePropertiesFile(filename + ".properties");
    }

    return EXIT_SUCCESS;
}

bool ScsiDump::GetDeviceInfo(inquiry_info_t& inq_info)
{
    DisplayBoardId();

    if (!DisplayInquiry(inq_info, true)) {
    	return false;
    }

    for (int attempt = 0; ; ++attempt) {
        TestUnitReady();
        RequestSense();

        const int key = buffer[2] & 0x0f;

        if (key == 0) {
            break;
        }

        if (key != 0x06 &&
            !(key == 0x02 && buffer[12] == 0x04 && buffer[13] == 0x01)) {
            throw phase_exception("Device not ready");
        }

        if (attempt >= 59) {
            throw phase_exception("Device readiness timeout");
        }

        const timespec retry = {.tv_sec = 2, .tv_nsec = 0};
        nanosleep(&retry, nullptr);
    }

    const auto [capacity, sector_size] = ReadCapacity();
    inq_info.capacity = capacity;
    inq_info.sector_size = sector_size;

    cout << "Sectors:     " << capacity << "\n"
         << "Sector size: " << sector_size << " bytes\n"
         << "Capacity:    " << sector_size * capacity / 1024 / 1024 << " MiB (" << sector_size * capacity
         << " bytes)\n"
         << DIVIDER << "\n\n"
         << flush;

    return true;
}

void ScsiDump::inquiry_info::GeneratePropertiesFile(const string& property_file) const
{
	ofstream prop_stream(property_file);

    prop_stream << "{" << endl;
    prop_stream << "   \"vendor\": \"" << vendor << "\"," << endl;
    prop_stream << "   \"product\": \"" << product << "\"," << endl;
    prop_stream << "   \"revision\": \"" << revision << "\"," << endl;
    prop_stream << "   \"block_size\": \"" << sector_size << "\"" << endl;
    prop_stream << "}" << endl;

    if (prop_stream.fail()) {
        spdlog::warn("Unable to create properties file '" + property_file + "'");
    }
}
