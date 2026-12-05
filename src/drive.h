#pragma once
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <cstdint>

// struct for LBA mapping
struct DVD_File_Map {
    std::string file_name;
    std::filesystem::path full_path;
    uint32_t start_lba;
    uint32_t end_lba;
    uint64_t file_size;
};

class DVD_Drive {
private:
    std::filesystem::path video_ts_path;
    std::vector<DVD_File_Map> file_layouts;
    uint32_t current_lba;
    uint32_t total_sectors;
    bool is_media_inserted;

    std::vector<std::string>* ui_logs;

    // Cached read handle: avoids reopening the file for every sector.
    std::ifstream cached_stream;
    std::string   cached_stream_name;
    uint32_t      cached_next_lba = 0xFFFFFFFF; // LBA the stream is positioned at

    void log_to_informer(const std::string& message);
    void build_sector_layout();
    void close_cached_stream();
    void reset_layout();
    void unmount_iso();
    bool find_video_ts_mount(std::string& out) const;

    std::string iso_loop_device;   // Linux loop device for a mounted ISO
    std::string iso_mount_point;   // mount point of the mounted ISO
    std::string iso_image_path;    // path to the mounted ISO image

public:
    DVD_Drive();
    ~DVD_Drive();

    // connect informer
    void connect_informer(std::vector<std::string>& logs);

    bool mount_folder(const std::string& path, bool preserve_iso = false);
    void eject();

    // Mount a DVD-Video ISO via the OS (udisksctl on Linux, Mount-DiskImage on
    // Windows) and return the VIDEO_TS folder inside the mounted image.
    bool mount_iso(const std::string& iso_path, std::string& out_mount_folder,
                   std::string& out_error);

    // Find a mounted optical disc with a VIDEO_TS folder; mount /dev/sr0 first
    // on Linux if needed. On Windows, scans drive letters.
    bool mount_optical_drive(std::string& out_folder, std::string& out_error);

    // reading methods
    bool seek_to_lba(uint32_t target_lba);
    bool read_sector(uint32_t target_lba, uint8_t* buffer_2048_bytes);
    uint32_t get_file_start_lba(const std::string& filename) const;
    uint32_t get_file_sector_count(const std::string& filename) const;
    bool get_file_full_path(const std::string& filename, std::string& out_path) const;
    std::vector<std::string> get_vob_files() const;

    // status getters
    bool is_inserted() const { return is_media_inserted; }
    uint32_t get_current_lba() const { return current_lba; }
    uint32_t get_total_sectors() const { return total_sectors; }
};
