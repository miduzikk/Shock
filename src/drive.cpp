#include "drive.h"
#include <iostream>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <sstream>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#define popen  _popen
#define pclose _pclose
#endif

namespace {

std::string run_cmd(const std::string& cmd) {
    std::string out;
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), f)) out += buf;
    pclose(f);
    return out;
}

std::string trim_dots(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n.");
    size_t b = s.find_last_not_of(" \t\r\n.");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

std::string after_key(const std::string& s, const std::string& key) {
    size_t p = s.find(key);
    if (p == std::string::npos) return "";
    return trim_dots(s.substr(p + key.size()));
}


bool find_video_ts_in(const std::string& dir, std::string& out) {
    auto upper = [](std::string v) {
        std::transform(v.begin(), v.end(), v.begin(), ::toupper);
        return v;
    };
    auto has_ifo = [&](const std::string& d) -> bool {
        std::error_code e2;
        if (!std::filesystem::is_directory(d, e2)) return false;
        for (auto& f : std::filesystem::directory_iterator(d, e2)) {
            if (e2) break;
            if (!f.is_regular_file()) continue;
            if (upper(f.path().filename().string()) == "VIDEO_TS.IFO") return true;
        }
        return false;
    };
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;
    if (has_ifo(dir)) { out = dir; return true; }
    for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!e.is_directory()) continue;
        if (upper(e.path().filename().string()) == "VIDEO_TS" && has_ifo(e.path().string())) {
            out = e.path().string();
            return true;
        }
    }
    return false;
}

} // namespace

// this function sorts DVD-Video files to sectors
/*
 * 1) VIDEO_TS.IFO
 * 2) VTS_... .IFO
 * 3) VIDEO_TS.VOB
 * 4) VTS_... .VOB
 * 5) VIDEO_TS.BUP
 * 6) VTS_... .BUP
*/
bool compare_dvd_files(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::string name_a = a.filename().string();
    std::string name_b = b.filename().string();

    std::transform(name_a.begin(), name_a.end(), name_a.begin(), ::toupper);
    std::transform(name_b.begin(), name_b.end(), name_b.begin(), ::toupper);

    std::string ext_a = a.extension().string();
    std::string ext_b = b.extension().string();
    std::transform(ext_a.begin(), ext_a.end(), ext_a.begin(), ::toupper);
    std::transform(ext_b.begin(), ext_b.end(), ext_b.begin(), ::toupper);

    auto get_ext_priority = [](const std::string& ext) {
        if (ext == ".IFO") return 0;
        if (ext == ".VOB") return 1;
        if (ext == ".BUP") return 2;
        return 3;
    };

    int prio_a = get_ext_priority(ext_a);
    int prio_b = get_ext_priority(ext_b);

    // IFO -> VOB -> BUP
    if (prio_a != prio_b) {
        return prio_a < prio_b;
    }

    if (name_a.rfind("VIDEO_TS", 0) == 0 && name_b.rfind("VIDEO_TS", 0) != 0) return true;
    if (name_b.rfind("VIDEO_TS", 0) == 0 && name_a.rfind("VIDEO_TS", 0) != 0) return false;

    return name_a < name_b;
}



DVD_Drive::DVD_Drive()
: current_lba(0), total_sectors(0), is_media_inserted(false), ui_logs(nullptr) {}

DVD_Drive::~DVD_Drive() {
    eject();
}

void DVD_Drive::connect_informer(std::vector<std::string>& logs) {
    ui_logs = &logs;
}

void DVD_Drive::log_to_informer(const std::string& message) {
    if (ui_logs) {
        ui_logs->push_back("[DRIVE] " + message);
    }
}

void DVD_Drive::close_cached_stream() {
    if (cached_stream.is_open()) cached_stream.close();
    cached_stream.clear();
    cached_stream_name.clear();
    cached_next_lba = 0xFFFFFFFF;
}

void DVD_Drive::reset_layout() {
    close_cached_stream();
    file_layouts.clear();
    total_sectors = 0;
    current_lba = 0;
    is_media_inserted = false;
}

void DVD_Drive::unmount_iso() {
#ifdef _WIN32
    if (!iso_image_path.empty()) {
        run_cmd("powershell -NoProfile -Command \"Dismount-DiskImage -ImagePath '" +
                iso_image_path + "' -ErrorAction SilentlyContinue\" 2>&1");
    }
#else
    if (!iso_loop_device.empty()) {
        run_cmd("udisksctl unmount -b " + iso_loop_device + " 2>&1");
        run_cmd("udisksctl loop-delete -b " + iso_loop_device + " 2>&1");
    }
#endif
    iso_loop_device.clear();
    iso_mount_point.clear();
    iso_image_path.clear();
}

void DVD_Drive::eject() {
    if (is_media_inserted)
        log_to_informer("Ejecting media. Virtual laser head parked.");
    unmount_iso();
    reset_layout();
    video_ts_path.clear();
}

bool DVD_Drive::find_video_ts_mount(std::string& out) const {
#ifdef _WIN32
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(drives & (1u << i))) continue;
        char l = (char)('A' + i);
        std::string root = std::string(1, l) + ":\\";
        UINT type = GetDriveTypeA(root.c_str());
        if (type != DRIVE_CDROM && type != DRIVE_FIXED && type != DRIVE_REMOVABLE)
            continue;
        if (find_video_ts_in(root, out)) return true;
    }
    return false;
#else
    auto check = [&](const std::string& dir) -> bool {
        if (dir.empty()) return false;
        return find_video_ts_in(dir, out);
    };

    std::ifstream mounts("/proc/mounts");
    std::string line;
    while (std::getline(mounts, line)) {
        std::istringstream iss(line);
        std::string dev, mnt, fstype;
        iss >> dev >> mnt >> fstype;
        if (fstype == "iso9660" || fstype == "udf" ||
            dev.find("/dev/sr") != std::string::npos) {
            if (check(mnt)) return true;
        }
    }

    const char* bases[] = { "/media", "/run/media" };
    for (const char* base : bases) {
        if (check(base)) return true;
        std::error_code ec;
        if (!std::filesystem::is_directory(base, ec)) continue;
        for (auto& e1 : std::filesystem::directory_iterator(base, ec)) {
            if (ec) break;
            if (!e1.is_directory()) continue;
            if (check(e1.path().string())) return true;
            for (auto& e2 : std::filesystem::directory_iterator(e1.path(), ec)) {
                if (ec) break;
                if (e2.is_directory() && check(e2.path().string())) return true;
            }
        }
    }
    const char* fixed[] = { "/cdrom", "/media/cdrom", "/mnt/cdrom", "/mnt/dvd" };
    for (const char* d : fixed) if (check(d)) return true;
    return false;
#endif
}

bool DVD_Drive::mount_iso(const std::string& iso_path, std::string& out_mount_folder,
                          std::string& out_error) {
    out_mount_folder.clear();
    out_error.clear();
    if (iso_path.empty() || !std::filesystem::exists(iso_path)) {
        out_error = "ISO file not found";
        return false;
    }
    eject();

#ifdef _WIN32
    std::string quoted = "'" + iso_path + "'";
    std::string o = run_cmd("powershell -NoProfile -Command \"Mount-DiskImage -ImagePath " +
                            quoted + " -ErrorAction Stop\" 2>&1");
    std::string letter = trim_dots(run_cmd(
        "powershell -NoProfile -Command \"(Get-DiskImage -ImagePath " + quoted +
        " | Get-Volume).DriveLetter\""));
    if (!letter.empty()) {
        std::string root = std::string(1, letter[0]) + ":\\";
        if (find_video_ts_in(root, out_mount_folder)) {
            iso_image_path = iso_path; return true;
        }
    }
    if (find_video_ts_mount(out_mount_folder)) { iso_image_path = iso_path; return true; }
    out_error = o.empty() ? "Failed to mount ISO" : o;
    return false;
#else
    std::string setup = run_cmd("udisksctl loop-setup -f \"" + iso_path + "\" 2>&1");
    std::string loop;
    size_t p = setup.find("/dev/loop");
    if (p != std::string::npos) {
        size_t e = p;
        while (e < setup.size() && !std::isspace((unsigned char)setup[e])) e++;
        loop = trim_dots(setup.substr(p, e - p));
    }
    if (loop.empty()) {
        out_error = setup.empty() ? "udisksctl not available" : setup;
        return false;
    }
    std::string m;
    std::string mount;
    for (int attempt = 0; attempt < 20; attempt++) {
        m = run_cmd("udisksctl mount -b " + loop + " 2>&1");
        mount = after_key(m, " at ");
        if (!mount.empty()) break;
        if (m.find("already mounted") != std::string::npos) {
            // Parse an existing mount point from the message if present.
            mount = after_key(m, " at ");
            if (!mount.empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (mount.empty()) {
        out_error = m;
        run_cmd("udisksctl loop-delete -b " + loop + " 2>&1");
        return false;
    }
    iso_loop_device = loop;
    iso_mount_point = mount;
    iso_image_path = iso_path;
    if (!find_video_ts_in(mount, out_mount_folder)) out_mount_folder = mount;
    return true;
#endif
}

bool DVD_Drive::mount_optical_drive(std::string& out_folder, std::string& out_error) {
    out_folder.clear();
    out_error.clear();
    if (find_video_ts_mount(out_folder)) return true;
#ifndef _WIN32
    const char* devices[] = { "/dev/sr0", "/dev/cdrom" };
    for (const char* dev : devices) {
        if (!std::filesystem::exists(dev)) continue;
        std::string m = run_cmd(std::string("udisksctl mount -b ") + dev + " 2>&1");
        std::string mount = after_key(m, " at ");
        if (!mount.empty()) {
            if (find_video_ts_in(mount, out_folder)) return true;
            out_error = "Mounted " + mount + " but no VIDEO_TS found";
        } else {
            out_error = m;
        }
    }
    if (out_error.empty()) out_error = "No optical disc detected / mounted.";
    return false;
#else
    out_error = "No optical disc with VIDEO_TS found.";
    return false;
#endif
}

bool DVD_Drive::mount_folder(const std::string& path, bool preserve_iso) {
    if (preserve_iso) reset_layout();
    else eject();
    video_ts_path = std::filesystem::path(path);

    if (!std::filesystem::exists(video_ts_path) || !std::filesystem::is_directory(video_ts_path)) {
        log_to_informer("ERROR: Path does not exist or is not a directory!");
        return false;
    }

    // Accept either the VIDEO_TS folder itself or a disc root that contains
    // VIDEO_TS (and typically AUDIO_TS). If there are no DVD files directly in
    // the chosen folder, descend into a nested VIDEO_TS directory.
    auto has_dvd_files = [](const std::filesystem::path& dir) -> bool {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (ec || !e.is_regular_file()) continue;
            std::string ext = e.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::toupper);
            if (ext == ".IFO" || ext == ".VOB" || ext == ".BUP") return true;
        }
        return false;
    };
    if (!has_dvd_files(video_ts_path)) {
        std::filesystem::path nested = video_ts_path / "VIDEO_TS";
        if (std::filesystem::is_directory(nested)) {
            video_ts_path = nested;
        } else {
            std::error_code ec;
            for (const auto& e : std::filesystem::directory_iterator(video_ts_path, ec)) {
                if (ec || !e.is_directory()) continue;
                std::string name = e.path().filename().string();
                std::string lower = name;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                if (lower == "video_ts") { video_ts_path = e.path(); break; }
            }
        }
        if (video_ts_path.filename() == "VIDEO_TS" ||
            video_ts_path.filename().string() == "video_ts")
            log_to_informer("Found nested VIDEO_TS folder: " + video_ts_path.string());
    }

    log_to_informer("Mounting VIDEO_TS folder: " + video_ts_path.string());
    build_sector_layout();

    if (file_layouts.empty()) {
        log_to_informer("ERROR: No valid DVD-Video files found in directory!");
        is_media_inserted = false;
        return false;
    }

    is_media_inserted = true;
    current_lba = 0;
    log_to_informer("Media mounted successfully. Total sectors: " + std::to_string(total_sectors));
    return true;
}

// sort files & folders to LBA
void DVD_Drive::build_sector_layout() {
    std::vector<std::filesystem::path> dvd_files;

    for (const auto& entry : std::filesystem::directory_iterator(video_ts_path)) {
        if (entry.is_regular_file()) {
            std::string ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::toupper);

            if (ext == ".IFO" || ext == ".VOB" || ext == ".BUP") {
                dvd_files.push_back(entry.path());
            }
        }
    }

    std::sort(dvd_files.begin(), dvd_files.end(), compare_dvd_files);
    uint32_t next_start_lba = 0;

    for (const auto& file : dvd_files) {
        uint64_t size = std::filesystem::file_size(file);
        uint32_t sectors_needed = (size + 2047) / 2048;

        DVD_File_Map layout;
        layout.file_name = file.filename().string();
        std::transform(layout.file_name.begin(), layout.file_name.end(), layout.file_name.begin(), ::toupper);

        layout.full_path = file;
        layout.start_lba = next_start_lba;
        layout.end_lba = next_start_lba + sectors_needed - 1;
        layout.file_size = size;

        file_layouts.push_back(layout);

        log_to_informer("Map: " + layout.file_name + " assigned to LBA [" +
        std::to_string(layout.start_lba) + " ... " + std::to_string(layout.end_lba) + "]");

        next_start_lba += sectors_needed;
    }

    total_sectors = next_start_lba;
}

bool DVD_Drive::seek_to_lba(uint32_t target_lba) {
    if (!is_media_inserted || target_lba >= total_sectors) return false;
    current_lba = target_lba;
    return true;
}

uint32_t DVD_Drive::get_file_start_lba(const std::string& filename) const { // <--- Проверь DVD_Drive:: и const!
    std::string upper_name = filename;
    std::transform(upper_name.begin(), upper_name.end(), upper_name.begin(), ::toupper);

    for (const auto& layout : file_layouts) {
        if (layout.file_name == upper_name) {
            return layout.start_lba;
        }
    }
    return 0xFFFFFFFF;
}

bool DVD_Drive::get_file_full_path(const std::string& filename, std::string& out_path) const {
    std::string upper_name = filename;
    std::transform(upper_name.begin(), upper_name.end(), upper_name.begin(), ::toupper);

    for (const auto& layout : file_layouts) {
        if (layout.file_name == upper_name) {
            out_path = layout.full_path.string();
            return true;
        }
    }
    return false;
}

uint32_t DVD_Drive::get_file_sector_count(const std::string& filename) const {
    std::string upper_name = filename;
    std::transform(upper_name.begin(), upper_name.end(), upper_name.begin(), ::toupper);

    for (const auto& layout : file_layouts) {
        if (layout.file_name == upper_name) {
            return layout.end_lba - layout.start_lba + 1;
        }
    }
    return 0;
}

std::vector<std::string> DVD_Drive::get_vob_files() const {
    std::vector<std::string> result;
    for (const auto& layout : file_layouts) {
        if (layout.file_name.size() > 4 &&
            layout.file_name.substr(layout.file_name.size() - 4) == ".VOB") {
            result.push_back(layout.file_name);
        }
    }
    return result;
}

bool DVD_Drive::read_sector(uint32_t target_lba, uint8_t* buffer_2048_bytes) {
    if (!is_media_inserted) return false;

    // do seek if needed to read new sector
    if (target_lba != current_lba) {
        if (!seek_to_lba(target_lba)) return false;
    }

    // search which file owns this LBA sector
    for (const auto& layout : file_layouts) {
        if (target_lba >= layout.start_lba && target_lba <= layout.end_lba) {
            // Keep one file handle open; reopen only when switching files.
            if (cached_stream_name != layout.file_name || !cached_stream.is_open()) {
                close_cached_stream();
                cached_stream.open(layout.full_path, std::ios::binary);
                if (!cached_stream.is_open()) {
                    log_to_informer("ERROR: Failed to open file " + layout.file_name + " for reading!");
                    return false;
                }
                cached_stream_name = layout.file_name;
                cached_next_lba = layout.start_lba;
            }

            uint64_t file_offset = (uint64_t)(target_lba - layout.start_lba) * 2048;
            // Sequential scans are the common case: skip the seek when the
            // stream already points at this sector.
            if (target_lba != cached_next_lba) {
                cached_stream.clear();
                cached_stream.seekg((std::streamoff)file_offset);
            }
            cached_stream.read((char*)buffer_2048_bytes, 2048);
            cached_next_lba = target_lba + 1;
            if (cached_stream.gcount() < 2048) {
                // Last sector of a file may be partially padded.
                std::memset(buffer_2048_bytes + cached_stream.gcount(), 0,
                            2048 - (size_t)cached_stream.gcount());
            }

            current_lba++;
            return true;
        }
    }

    return false;
}
