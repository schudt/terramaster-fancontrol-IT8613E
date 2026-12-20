// MIT License

// Copyright (c) 2019 Eudean Sun

// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:

// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.

// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>

#ifdef __linux__
#include <sys/io.h>
#else
// Stubs so the pure logic can be unit-tested on non-Linux hosts
static inline void outb(unsigned char, unsigned short) {}
static inline unsigned char inb(unsigned short) { return 0; }
static inline int iopl(int) { return -1; }
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Default config file location
static const char *DEFAULT_CONFIG_PATH = "/etc/fancontrol.conf";

// These defaults can be overridden via config file or CLI
static bool debug = false; // Turn on/off logging
static int interval = 10;  // How often we poll for temperatures

// Fan curve temperatures (in Celsius)
static int temp_low = 40;      // Below this: fans at minimum speed
static int temp_high = 60;     // Above this: fans at maximum speed
// Between temp_low and temp_high: linear interpolation

// Fan speed limits (PWM 0-255)
static int fan_min = 80;       // ~30% - minimum fan speed (never go below this)
static int fan_max = 255;      // 100% - maximum fan speed
static int fan_start = 100;    // ~40% - fan speed at temp_low
const static uint8_t port = 0x2e;
static uint16_t ecbar = 0x00;
static std::string graphite_server; // empty = disabled
static int graphite_port = 0;
static int cputemp_max_values = 10; // Number of values for rolling average of cpu temperature
static bool auto_detect_drives = true; // Auto-detect drives by default
static bool include_nvme = true; // Include NVMe drives in auto-detection
static bool include_hdd = true;  // Include HDD/SSD drives in auto-detection
static int cpu_temp_offset = 20; // CPU temperature offset compared to drives
static bool respect_standby = true; // Don't wake sleeping drives for temperature check
static bool monitor_only = false; // Monitor mode: only output temps, don't control fans

// Sensor read results that are not a temperature
static const int TEMP_UNAVAILABLE = -1; // sensor could not be read
static const int TEMP_SLEEPING = -2;    // drive in standby, deliberately not queried

static const int COMMAND_TIMEOUT_S = 5;       // per external command (smartctl, nvme, sensors)
static const int GRAPHITE_TIMEOUT_MS = 2000;  // connect and send
static const int GRAPHITE_RETRY_S = 60;       // pause between reconnect attempts

// Set by SIGTERM/SIGINT/SIGHUP; the main loop exits and puts the fans in a safe state
static volatile sig_atomic_t stop_requested = 0;

void handle_stop_signal(int)
{
    stop_requested = 1;
}

// Drive structure to hold drive info
struct DriveInfo {
    std::string name;
    std::string type; // "hdd", "ssd", "nvme"
    std::string path;
};

void iowrite(uint8_t reg, uint8_t val)
{
  outb(reg, port);
  outb(val, port + 1);
}

uint8_t ioread(uint8_t reg)
{
  outb(reg, port);
  return inb(port + 1);
}

void ecwrite(uint8_t reg, uint8_t val)
{
  outb(reg, ecbar + 5);
  outb(val, ecbar + 6);
}

uint8_t ecread(uint8_t reg)
{
  outb(reg, ecbar + 5);
  return inb(ecbar + 6);
}

// Trim whitespace from string
std::string trim(const std::string &str)
{
    size_t first = str.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\r\n");
    return str.substr(first, last - first + 1);
}

// Parse integer, warn and keep fallback on garbage instead of crashing
int parse_int(const std::string &value, const char *key, int fallback)
{
    try {
        return std::stoi(value);
    } catch (...) {
        printf("Warning: invalid value '%s' for %s, keeping %d\n", value.c_str(), key, fallback);
        return fallback;
    }
}

// Parse a boolean setting. Unknown spellings warn and keep the previous value
// instead of silently turning the setting off.
bool parse_bool(const std::string &value, const char *key, bool fallback)
{
    std::string v;
    for (char c : value) v += (char)tolower((unsigned char)c);

    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;

    printf("Warning: invalid value '%s' for %s, keeping %s\n",
           value.c_str(), key, fallback ? "true" : "false");
    return fallback;
}

// Normalize a config value: strip surrounding quotes, or cut a trailing
// inline comment ("80  # quiet") from an unquoted value.
std::string clean_value(const std::string &raw)
{
    std::string value = trim(raw);
    if (value.empty()) return value;

    if (value[0] == '"' || value[0] == '\'') {
        size_t end = value.find(value[0], 1);
        if (end != std::string::npos) return value.substr(1, end - 1);
        return value;
    }

    for (size_t i = 0; i < value.size(); ++i) {
        if ((value[i] == '#' || value[i] == ';') &&
            (i == 0 || isspace((unsigned char)value[i - 1]))) {
            return trim(value.substr(0, i));
        }
    }
    return value;
}

// Drive names get interpolated into shell commands (smartctl/nvme),
// so restrict them to alphanumerics to rule out injection
bool is_valid_drive_name(const std::string &name)
{
    if (name.empty()) return false;
    for (char c : name) {
        if (!isalnum((unsigned char)c)) return false;
    }
    return true;
}

// Run a shell command and capture its stdout. Returns false if the command
// could not be started, did not finish within timeout_s, or a stop signal
// arrived. A hung smartctl on a dying disk must not stall the fan loop.
bool run_command(const std::string &cmd, std::string &output, int timeout_s = COMMAND_TIMEOUT_S)
{
    output.clear();

    int fds[2];
    if (pipe(fds) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/sh", "sh", "-c", cmd.c_str(), (char *)NULL);
        _exit(127);
    }

    // Own process group, so a timeout can kill the whole pipeline
    setpgid(pid, pid);
    close(fds[1]);

    bool completed = false;
    time_t deadline = time(NULL) + timeout_s;
    char buf[1024];

    while (!stop_requested) {
        long remaining = (long)(deadline - time(NULL));
        if (remaining <= 0) break;

        struct pollfd pfd = {fds[0], POLLIN, 0};
        int rc = poll(&pfd, 1, (int)(remaining * 1000));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) break;

        ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            completed = (n == 0);
            break;
        }
        output.append(buf, (size_t)n);
    }

    close(fds[0]);
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return completed;
}

// Check if a file exists
bool file_exists(const char *path)
{
    struct stat buffer;
    return (stat(path, &buffer) == 0);
}

// Check if a block device is a rotational drive (HDD) or not (SSD/NVMe)
bool is_rotational(const std::string &device)
{
    std::string path = "/sys/block/" + device + "/queue/rotational";
    std::ifstream file(path);
    if (file.is_open()) {
        int val;
        file >> val;
        return val == 1;
    }
    return false;
}

// Detect if device is NVMe
bool is_nvme(const std::string &device)
{
    return device.find("nvme") == 0;
}

// Detect available drives in the system
std::vector<DriveInfo> detect_drives()
{
    std::vector<DriveInfo> drives;
    DIR *dir = opendir("/sys/block");
    
    if (dir == nullptr) {
        if (debug) printf("Warning: Could not open /sys/block for drive detection\n");
        return drives;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        
        // Skip . and ..
        if (name == "." || name == "..") continue;
        
        // Skip loop, ram, dm devices
        if (name.find("loop") == 0 || name.find("ram") == 0 || 
            name.find("dm-") == 0 || name.find("sr") == 0 ||
            name.find("fd") == 0) continue;
        
        // Check if this is a physical device by checking for a device symlink
        std::string device_path = "/sys/block/" + name + "/device";
        if (!file_exists(device_path.c_str())) continue;
        
        DriveInfo drive;
        drive.name = name;
        drive.path = "/dev/" + name;
        
        // Names end up in shell commands; skip anything unusual
        if (!is_valid_drive_name(name)) continue;

        if (is_nvme(name)) {
            drive.type = "nvme";
            if (include_nvme) drives.push_back(drive);
        } else if (name.find("sd") == 0) {
            // SATA/SAS drive
            drive.type = is_rotational(name) ? "hdd" : "ssd";
            if (include_hdd) drives.push_back(drive);
        }
    }

    closedir(dir);

    // Sort drives by name for consistent ordering
    std::sort(drives.begin(), drives.end(), [](const DriveInfo &a, const DriveInfo &b) {
        return a.name < b.name;
    });

    return drives;
}

std::string join_names(const std::vector<std::string> &names)
{
    std::string joined;
    for (const auto &name : names) {
        if (!joined.empty()) joined += ", ";
        joined += name;
    }
    return joined.empty() ? "(none)" : joined;
}

// Parse config file
bool parse_config_file(const char *config_path, std::string &drive_list_out)
{
    std::ifstream file(config_path);
    if (!file.is_open()) {
        return false;
    }

    std::string line;
    int line_no = 0;

    while (std::getline(file, line)) {
        line_no++;
        line = trim(line);

        // Skip empty lines and comments
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        // Section headers are cosmetic; keys are global
        if (line[0] == '[' && line.back() == ']') continue;

        // Parse key=value pairs
        size_t eq_pos = line.find('=');
        if (eq_pos == std::string::npos) {
            printf("Warning: %s:%d: ignoring line without '=': %s\n", config_path, line_no, line.c_str());
            continue;
        }

        std::string key = trim(line.substr(0, eq_pos));
        std::string value = clean_value(line.substr(eq_pos + 1));

        // General settings
        if (key == "debug") {
            debug = parse_bool(value, "debug", debug);
        } else if (key == "interval") {
            interval = parse_int(value, "interval", interval);
        } else if (key == "cpu_avg" || key == "cpu_avg_samples") {
            cputemp_max_values = parse_int(value, "cpu_avg_samples", cputemp_max_values);
        } else if (key == "cpu_temp_offset") {
            cpu_temp_offset = parse_int(value, "cpu_temp_offset", cpu_temp_offset);
        } else if (key == "graphite_server") {
            size_t colon_pos = value.find(':');
            if (colon_pos != std::string::npos) {
                graphite_server = value.substr(0, colon_pos);
                graphite_port = parse_int(value.substr(colon_pos + 1), "graphite_port", 0);
            } else {
                printf("Warning: graphite_server must be <ip:port>, ignoring '%s'\n", value.c_str());
            }
        }
        // Fan curve settings
        else if (key == "temp_low") {
            temp_low = parse_int(value, "temp_low", temp_low);
        } else if (key == "temp_high") {
            temp_high = parse_int(value, "temp_high", temp_high);
        } else if (key == "fan_min") {
            fan_min = parse_int(value, "fan_min", fan_min);
        } else if (key == "fan_max") {
            fan_max = parse_int(value, "fan_max", fan_max);
        } else if (key == "fan_start") {
            fan_start = parse_int(value, "fan_start", fan_start);
        }
        // Drive settings
        else if (key == "drive_list" || key == "drives") {
            drive_list_out = value;
            auto_detect_drives = false; // Disable auto-detect if drives are manually specified
        } else if (key == "auto_detect" || key == "auto_detect_drives") {
            auto_detect_drives = parse_bool(value, "auto_detect", auto_detect_drives);
        } else if (key == "include_nvme") {
            include_nvme = parse_bool(value, "include_nvme", include_nvme);
        } else if (key == "include_hdd" || key == "include_sata") {
            include_hdd = parse_bool(value, "include_hdd", include_hdd);
        } else if (key == "respect_standby") {
            respect_standby = parse_bool(value, "respect_standby", respect_standby);
        } else {
            printf("Warning: %s:%d: unknown setting '%s' ignored\n", config_path, line_no, key.c_str());
        }
    }

    if (debug) printf("Read config file: %s\n", config_path);
    return true;
}

std::vector<std::string> split_drive_names(const std::string &drive_list)
{
    std::vector<std::string> drives;
    std::stringstream ss(drive_list);
    std::string item;

    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) {
            drives.push_back(item);
        }
    }

    return drives;
}

void print_usage() {
    printf("Usage:\n"
           "\n"
           " fancontrol [--config=<path>] [--auto_detect] [options]\n"
           "\n"
           "Configuration:\n"
           "  --config=<path>       Path to config file (default: /etc/fancontrol.conf)\n"
           "  --generate-config[=<path>]  Generate a sample config file and exit\n"
           "  --force               Let --generate-config overwrite an existing file\n"
           "\n"
           "Drive Options:\n"
           "  --drive_list=<list>   Comma-separated list of drive names e.g. 'sda,nvme0n1'\n"
           "  --auto_detect         Auto-detect drives (default)\n"
           "  --no_nvme             Exclude NVMe drives from auto-detection\n"
           "  --no_hdd              Exclude HDD/SSD drives from auto-detection\n"
           "\n"
           "Fan Curve (simple, recommended):\n"
           "  --temp_low=<value>    Temperature for minimum fan speed (default: 40°C)\n"
           "  --temp_high=<value>   Temperature for maximum fan speed (default: 60°C)\n"
           "  --fan_min=<value>     Minimum PWM, fans never go below (default: 80 ~30%%)\n"
           "  --fan_start=<value>   Fan PWM at temp_low (default: 100 ~40%%)\n"
           "  --fan_max=<value>     Maximum PWM at temp_high (default: 255 100%%)\n"
           "\n"
           "Other:\n"
           "  --debug=<0|1>         Enable debug logging (default: 0)\n"
           "  --interval=<value>    Polling interval in seconds (default: 10)\n"
           "  --cpu_temp_offset=<value>  CPU temp offset vs drives (default: 20°C)\n"
           "  --graphite_server=<ip:port>  Graphite server for metrics\n"
           "  --monitor-only        Only display temps and fan speed, don't control fans\n"
           "\n"
           "Fan curve example (with defaults):\n"
           "  Below 40°C  -> 30%% (quiet)\n"
           "  At 40°C     -> 40%% (fan_start)\n"
           "  At 50°C     -> 70%% (interpolated)\n"
           "  At 60°C+    -> 100%% (full speed)\n"
           "\n"
           "Config file settings are overridden by command line arguments.\n");
}

// Write a sample config. Refuses to replace an existing file unless forced.
bool generate_sample_config(const char *path, bool force) {
    if (!force && file_exists(path)) {
        printf("Error: %s already exists. Use --force to overwrite it.\n", path);
        return false;
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        printf("Error: Could not create config file at %s\n", path);
        return false;
    }

    fprintf(f, "# TerraMaster Fan Control Configuration\n");
    fprintf(f, "# Generated sample configuration file\n");
    fprintf(f, "\n");
    fprintf(f, "[general]\n");
    fprintf(f, "# Enable debug logging (true/false)\n");
    fprintf(f, "debug = false\n");
    fprintf(f, "\n");
    fprintf(f, "# Polling interval in seconds\n");
    fprintf(f, "interval = 10\n");
    fprintf(f, "\n");
    fprintf(f, "[drives]\n");
    fprintf(f, "# Auto-detect drives (recommended)\n");
    fprintf(f, "auto_detect = true\n");
    fprintf(f, "\n");
    fprintf(f, "# Include NVMe drives in monitoring\n");
    fprintf(f, "include_nvme = true\n");
    fprintf(f, "\n");
    fprintf(f, "# Include HDD/SSD (SATA/SAS) drives in monitoring\n");
    fprintf(f, "include_hdd = true\n");
    fprintf(f, "\n");
    fprintf(f, "# Don't wake sleeping SATA drives for temperature checks\n");
    fprintf(f, "# Sleeping drives are skipped (they are cool anyway)\n");
    fprintf(f, "respect_standby = true\n");
    fprintf(f, "\n");
    fprintf(f, "# Manual drive list (disables auto_detect if specified)\n");
    fprintf(f, "# drive_list = sda,sdb,sdc,sdd,nvme0n1\n");
    fprintf(f, "\n");
    fprintf(f, "[fan_curve]\n");
    fprintf(f, "# Simple fan curve: linear interpolation between temp_low and temp_high\n");
    fprintf(f, "#\n");
    fprintf(f, "# How it works:\n");
    fprintf(f, "#   - Below temp_low:  fans run at fan_min (quiet)\n");
    fprintf(f, "#   - At temp_low:     fans run at fan_start\n");
    fprintf(f, "#   - At temp_high:    fans run at fan_max (full speed)\n");
    fprintf(f, "#   - Between:         linear interpolation\n");
    fprintf(f, "#\n");
    fprintf(f, "# Example with defaults (temp_low=40, temp_high=60):\n");
    fprintf(f, "#   35°C -> 30%% (fan_min)\n");
    fprintf(f, "#   40°C -> 40%% (fan_start)\n");
    fprintf(f, "#   50°C -> 70%%\n");
    fprintf(f, "#   60°C -> 100%% (fan_max)\n");
    fprintf(f, "#\n");
    fprintf(f, "\n");
    fprintf(f, "# Temperature thresholds (Celsius)\n");
    fprintf(f, "temp_low = 40\n");
    fprintf(f, "temp_high = 60\n");
    fprintf(f, "\n");
    fprintf(f, "# Fan speed limits (PWM: 0-255)\n");
    fprintf(f, "# fan_min: absolute minimum, fans never go below this (~30%%)\n");
    fprintf(f, "fan_min = 80\n");
    fprintf(f, "\n");
    fprintf(f, "# fan_start: speed at temp_low (~40%%)\n");
    fprintf(f, "fan_start = 100\n");
    fprintf(f, "\n");
    fprintf(f, "# fan_max: maximum speed at temp_high (100%%)\n");
    fprintf(f, "fan_max = 255\n");
    fprintf(f, "\n");
    fprintf(f, "[cpu]\n");
    fprintf(f, "# CPU temperature offset compared to drives\n");
    fprintf(f, "# (CPU is allowed to be this many degrees hotter)\n");
    fprintf(f, "cpu_temp_offset = 20\n");
    fprintf(f, "\n");
    fprintf(f, "# Number of CPU temperature samples for rolling average\n");
    fprintf(f, "cpu_avg_samples = 10\n");
    fprintf(f, "\n");
    fprintf(f, "[graphite]\n");
    fprintf(f, "# Graphite server for metrics (optional)\n");
    fprintf(f, "# Format: ip:port\n");
    fprintf(f, "# graphite_server = 192.168.1.100:2003\n");
    
    fclose(f);
    printf("Sample configuration file generated at: %s\n", path);
    return true;
}

// Connect to the configured Graphite server. Returns fd or -1.
int graphite_connect()
{
    struct sockaddr_in servaddr;
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        printf("Error: Could not create Graphite socket\n");
        return -1;
    }

    memset(&servaddr, 0, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(graphite_port);

    if (inet_pton(AF_INET, graphite_server.c_str(), &servaddr.sin_addr) <= 0) {
        printf("Invalid Graphite address: %s\n", graphite_server.c_str());
        close(sockfd);
        return -1;
    }

    // Non-blocking connect with a short timeout: an unreachable metrics host
    // must never hold up fan control
    int flags = fcntl(sockfd, F_GETFL, 0);
    fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);

    bool connected = false;
    if (connect(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) == 0) {
        connected = true;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd = {sockfd, POLLOUT, 0};
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        connected = poll(&pfd, 1, GRAPHITE_TIMEOUT_MS) == 1 &&
                    getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &so_error, &len) == 0 &&
                    so_error == 0;
    }

    if (!connected) {
        if (debug) printf("Graphite connection to %s:%d failed\n", graphite_server.c_str(), graphite_port);
        close(sockfd);
        return -1;
    }

    // Back to blocking mode, but with a bounded send
    fcntl(sockfd, F_SETFL, flags);
    struct timeval tv;
    tv.tv_sec = GRAPHITE_TIMEOUT_MS / 1000;
    tv.tv_usec = (GRAPHITE_TIMEOUT_MS % 1000) * 1000;
    setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    return sockfd;
}

// Send a metric. MSG_NOSIGNAL so a dead peer can't SIGPIPE-kill the daemon;
// on failure the socket is closed and reconnected on the next poll cycle.
void send_to_graphite(int &sockfd, const char *message)
{
    if (sockfd < 0) return;
    if (send(sockfd, message, strlen(message), MSG_NOSIGNAL) < 0) {
        if (debug) printf("Graphite send failed, will reconnect\n");
        close(sockfd);
        sockfd = -1;
    }
}

// Simple fan curve calculation
// Returns PWM value based on temperature using linear interpolation
//
// Fan Curve Visualization:
//
//  fan_max |                  ********
//          |              ****
//          |          ****
// fan_start|      ****
//          |******
//  fan_min |---------------------------
//          temp_low      temp_high
//
int calculate_fan_speed(int temperature) {
    int pwm;
    if (temperature <= temp_low) {
        // Below temp_low: run at minimum speed
        pwm = fan_min;
    } else if (temperature >= temp_high) {
        // Above temp_high: run at maximum speed
        pwm = fan_max;
    } else {
        // Linear interpolation between temp_low and temp_high
        // Map temperature range to fan speed range
        double temp_range = temp_high - temp_low;
        double fan_range = fan_max - fan_start;
        double temp_ratio = (temperature - temp_low) / temp_range;
        pwm = fan_start + (int)(temp_ratio * fan_range);

        // Ensure we never go below fan_min
        if (pwm < fan_min) pwm = fan_min;
    }

    // Clamp to valid PWM range — the EC register is 8-bit, anything else wraps
    if (pwm < 0) pwm = 0;
    if (pwm > 255) pwm = 255;

    return pwm;
}

// Read a sysfs temperature file holding millidegrees Celsius.
// Returns whole degrees (never negative), or TEMP_UNAVAILABLE.
int read_millidegrees(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return TEMP_UNAVAILABLE;

    int millidegrees;
    int result = TEMP_UNAVAILABLE;
    if (fscanf(f, "%d", &millidegrees) == 1) {
        result = millidegrees < 0 ? 0 : millidegrees / 1000;
    }
    fclose(f);
    return result;
}

// Read temp1_input from a hwmon node below `dir`. Kernels differ in layout:
//   <dir>/hwmonN/temp1_input        (hwmon registered on a class device, e.g. NVMe on current kernels)
//   <dir>/hwmon/hwmonN/temp1_input  (older layout with a glue directory)
int read_hwmon_temp(const std::string &dir)
{
    DIR *d = opendir(dir.c_str());
    if (!d) return TEMP_UNAVAILABLE;

    int temp = TEMP_UNAVAILABLE;
    struct dirent *entry;
    while (temp == TEMP_UNAVAILABLE && (entry = readdir(d)) != nullptr) {
        if (strncmp(entry->d_name, "hwmon", 5) != 0) continue;

        std::string node = dir + "/" + entry->d_name;
        temp = read_millidegrees(node + "/temp1_input");
        if (temp == TEMP_UNAVAILABLE && strcmp(entry->d_name, "hwmon") == 0) {
            temp = read_hwmon_temp(node);
        }
    }
    closedir(d);
    return temp;
}

// Get temperature for NVMe drive - prefer hwmon (no process spawn) over nvme-cli
int get_nvme_temperature(const char *device)
{
    int temp = read_hwmon_temp(std::string("/sys/block/") + device + "/device");
    if (temp != TEMP_UNAVAILABLE) return temp;

    // Fallback: nvme-cli. For nvmeXnY, query nvmeX (the controller, not the
    // namespace): strip everything from the 'n' that follows the controller digits
    std::string controller(device);
    if (controller.compare(0, 4, "nvme") == 0) {
        size_t n_pos = controller.find('n', 4);
        if (n_pos != std::string::npos) {
            controller = controller.substr(0, n_pos);
        }
    }

    // LC_ALL=C to ensure Celsius output
    std::string output;
    if (!run_command("LC_ALL=C nvme smart-log /dev/" + controller +
                     " 2>/dev/null | grep -E '^temperature' | head -1", output)) {
        return TEMP_UNAVAILABLE;
    }

    size_t colon = output.find(':');
    if (colon == std::string::npos) return TEMP_UNAVAILABLE;

    temp = atoi(output.c_str() + colon + 1);
    return temp > 0 ? temp : TEMP_UNAVAILABLE;
}

// Get CPU temperature directly from sysfs (avoids spawning sensors process)
// Returns temperature in Celsius, or TEMP_UNAVAILABLE
int get_cpu_temperature_sysfs()
{
    // Prefer the x86 package thermal zone, found by type. Zone numbering is
    // not stable: thermal_zone0 is often acpitz (chassis ambient), which
    // reads ~28°C while the CPU package sits at 100°C.
    DIR *tz_dir = opendir("/sys/class/thermal");
    if (tz_dir) {
        int temp = TEMP_UNAVAILABLE;
        struct dirent *entry;
        while (temp == TEMP_UNAVAILABLE && (entry = readdir(tz_dir)) != nullptr) {
            if (strncmp(entry->d_name, "thermal_zone", 12) != 0) continue;

            std::string zone = std::string("/sys/class/thermal/") + entry->d_name;
            std::ifstream type_file(zone + "/type");
            std::string type;
            if (type_file >> type && type == "x86_pkg_temp") {
                temp = read_millidegrees(zone + "/temp");
            }
        }
        closedir(tz_dir);
        if (temp != TEMP_UNAVAILABLE) return temp;
    }

    // Otherwise the coretemp (Intel) or k10temp (AMD) hwmon device; temp1 is the package
    DIR *hwmon_dir = opendir("/sys/class/hwmon");
    if (hwmon_dir) {
        int temp = TEMP_UNAVAILABLE;
        struct dirent *entry;
        while (temp == TEMP_UNAVAILABLE && (entry = readdir(hwmon_dir)) != nullptr) {
            if (strncmp(entry->d_name, "hwmon", 5) != 0) continue;

            std::string node = std::string("/sys/class/hwmon/") + entry->d_name;
            std::ifstream name_file(node + "/name");
            std::string name;
            if (name_file >> name && (name == "coretemp" || name == "k10temp")) {
                temp = read_millidegrees(node + "/temp1_input");
            }
        }
        closedir(hwmon_dir);
        if (temp != TEMP_UNAVAILABLE) return temp;
    }

    return TEMP_UNAVAILABLE;
}

// CPU temperature: sysfs first, `sensors` command as a last resort
int get_cpu_temperature()
{
    int temp = get_cpu_temperature_sysfs();
    if (temp != TEMP_UNAVAILABLE) return temp;

    std::string output;
    if (!run_command("sensors 2>/dev/null | grep -i 'Package id' | awk -F'[+.°]' '{print $2}'", output)) {
        return TEMP_UNAVAILABLE;
    }

    temp = atoi(output.c_str());
    return temp > 0 ? temp : TEMP_UNAVAILABLE;
}

// Extract the drive temperature from `smartctl -A` output.
// Returns degrees Celsius, TEMP_SLEEPING if smartctl reported the drive in
// standby/sleep, or TEMP_UNAVAILABLE if no temperature was found.
//
// ATA attributes are matched by ID, not by name, because vendors name them
// differently (Temperature_Celsius, Temperature_Internal, Airflow_Temperature_Cel...):
//   194 = drive temperature (preferred), 190 = airflow temperature.
// SAS/SCSI drives print "Current Drive Temperature:     35 C" instead.
int parse_smartctl_temperature(const std::string &output)
{
    int temp_194 = TEMP_UNAVAILABLE;
    int temp_190 = TEMP_UNAVAILABLE;
    int temp_scsi = TEMP_UNAVAILABLE;

    std::stringstream lines(output);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("STANDBY") != std::string::npos ||
            line.find("standby") != std::string::npos ||
            line.find("SLEEP mode") != std::string::npos) {
            return TEMP_SLEEPING;
        }

        size_t scsi_pos = line.find("Current Drive Temperature:");
        if (scsi_pos != std::string::npos) {
            int value = atoi(line.c_str() + scsi_pos + strlen("Current Drive Temperature:"));
            if (value > 0) temp_scsi = value;
            continue;
        }

        // ID# ATTRIBUTE_NAME FLAG VALUE WORST THRESH TYPE UPDATED WHEN_FAILED RAW_VALUE
        std::stringstream fields(line);
        std::vector<std::string> tokens;
        std::string token;
        while (fields >> token) tokens.push_back(token);
        if (tokens.size() < 10) continue;

        int value = atoi(tokens[9].c_str());
        if (value <= 0) continue;
        if (tokens[0] == "194") temp_194 = value;
        else if (tokens[0] == "190") temp_190 = value;
    }

    if (temp_194 != TEMP_UNAVAILABLE) return temp_194;
    if (temp_190 != TEMP_UNAVAILABLE) return temp_190;
    return temp_scsi;
}

// Get temperature for SATA/SAS drive.
// Returns TEMP_SLEEPING if the drive is in standby (it is not woken up).
int get_sata_temperature(const char *device)
{
    // With respect_standby, pass -n standby so smartctl reports
    // "Device is in STANDBY mode" and exits instead of waking the drive
    const std::string standby_flag = respect_standby ? "-n standby " : "";
    std::string output;

    if (!run_command("smartctl " + standby_flag + "-A -d sat /dev/" + device + " 2>&1", output)) {
        return TEMP_UNAVAILABLE; // hung or failed to start; don't stall twice
    }
    int temp = parse_smartctl_temperature(output);
    if (temp != TEMP_UNAVAILABLE) return temp;

    // If that found nothing, try without -d sat (SAS drives, some USB bridges)
    if (!run_command("smartctl " + standby_flag + "-A /dev/" + device + " 2>&1", output)) {
        return TEMP_UNAVAILABLE;
    }
    return parse_smartctl_temperature(output);
}

// Sanity-check settings after config + CLI parsing. Returns false on fatal problems.
bool validate_settings()
{
    bool ok = true;

    if (interval < 1) {
        printf("Error: interval must be >= 1 second (got %d)\n", interval);
        ok = false;
    }
    if (cputemp_max_values < 1) {
        printf("Error: cpu_avg_samples must be >= 1 (got %d)\n", cputemp_max_values);
        ok = false;
    }
    if (temp_high <= temp_low) {
        printf("Error: temp_high (%d) must be greater than temp_low (%d)\n", temp_high, temp_low);
        ok = false;
    }
    if (fan_min < 0 || fan_min > 255 ||
        fan_start < 0 || fan_start > 255 ||
        fan_max < 0 || fan_max > 255) {
        printf("Error: fan_min/fan_start/fan_max must be in range 0-255 (got %d/%d/%d)\n",
               fan_min, fan_start, fan_max);
        ok = false;
    }
    if (ok && fan_max < fan_start) {
        printf("Error: fan_max (%d) must be >= fan_start (%d)\n", fan_max, fan_start);
        ok = false;
    }
    if (!graphite_server.empty() && (graphite_port < 1 || graphite_port > 65535)) {
        printf("Error: graphite port must be in range 1-65535 (got %d)\n", graphite_port);
        ok = false;
    }

    return ok;
}

// Log a sensor going bad or recovering once per change, not on every poll cycle
void note_sensor_state(std::map<std::string, bool> &failed, const std::string &name, bool ok)
{
    bool was_failed = failed[name];
    if (!ok && !was_failed) printf("Warning: no temperature reading from %s\n", name.c_str());
    if (ok && was_failed) printf("Temperature reading from %s is back\n", name.c_str());
    failed[name] = !ok;
}

// Both fan channels of the EC
void set_fan_pwm(uint8_t pwm)
{
    ecwrite(0x6b, pwm);
    ecwrite(0x73, pwm);
}

#ifndef FANCONTROL_NO_MAIN
int main(int argc, char *argv[])
{
    // Line-buffer stdout even when piped — output is low-volume status lines,
    // and a fully-buffered static binary shows nothing through a pipe
    setvbuf(stdout, NULL, _IOLBF, 0);

    const char *config_path = DEFAULT_CONFIG_PATH;
    bool config_explicit = false;
    std::string drive_list;
    bool generate_config = false;
    bool force = false;
    const char *generate_config_path = NULL;

    // First pass: check for config path and generate-config flag
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--config=", 9) == 0) {
            config_path = argv[i] + 9;
            config_explicit = true;
        } else if (strcmp(argv[i], "--generate-config") == 0) {
            generate_config = true;
            generate_config_path = DEFAULT_CONFIG_PATH;
        } else if (strncmp(argv[i], "--generate-config=", 18) == 0) {
            generate_config = true;
            generate_config_path = argv[i] + 18;
        } else if (strcmp(argv[i], "--force") == 0) {
            force = true;
        }
    }

    // Generate config and exit if requested
    if (generate_config) {
        return generate_sample_config(generate_config_path, force) ? 0 : 1;
    }

    // A config named on the command line must be readable; only the default
    // location is optional. Otherwise a typo would silently run on defaults.
    if (config_explicit || file_exists(config_path)) {
        if (!parse_config_file(config_path, drive_list)) {
            printf("Error: cannot read config file %s\n", config_path);
            return 1;
        }
        if (debug) printf("Loaded configuration from %s\n", config_path);
    }

    // Second pass: parse CLI arguments (override config file settings)
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--config=", 9) == 0) {
            // Already processed
        } else if (strncmp(argv[i], "--drive_list=", 13) == 0) {
            drive_list = argv[i] + 13;
            auto_detect_drives = false;
        } else if (strcmp(argv[i], "--auto_detect") == 0) {
            auto_detect_drives = true;
            drive_list.clear();
        } else if (strcmp(argv[i], "--no_nvme") == 0) {
            include_nvme = false;
        } else if (strcmp(argv[i], "--no_hdd") == 0) {
            include_hdd = false;
        } else if (strncmp(argv[i], "--debug=", 8) == 0) {
            debug = atoi(argv[i] + 8);
        } else if (strncmp(argv[i], "--interval=", 11) == 0) {
            interval = parse_int(argv[i] + 11, "interval", interval);
        // Fan curve parameters
        } else if (strncmp(argv[i], "--temp_low=", 11) == 0) {
            temp_low = parse_int(argv[i] + 11, "temp_low", temp_low);
        } else if (strncmp(argv[i], "--temp_high=", 12) == 0) {
            temp_high = parse_int(argv[i] + 12, "temp_high", temp_high);
        } else if (strncmp(argv[i], "--fan_min=", 10) == 0) {
            fan_min = parse_int(argv[i] + 10, "fan_min", fan_min);
        } else if (strncmp(argv[i], "--fan_start=", 12) == 0) {
            fan_start = parse_int(argv[i] + 12, "fan_start", fan_start);
        } else if (strncmp(argv[i], "--fan_max=", 10) == 0) {
            fan_max = parse_int(argv[i] + 10, "fan_max", fan_max);
        } else if (strncmp(argv[i], "--cpu_avg=", 10) == 0) {
            cputemp_max_values = parse_int(argv[i] + 10, "cpu_avg", cputemp_max_values);
        } else if (strncmp(argv[i], "--cpu_temp_offset=", 18) == 0) {
            cpu_temp_offset = parse_int(argv[i] + 18, "cpu_temp_offset", cpu_temp_offset);
        } else if (strncmp(argv[i], "--graphite_server=", 18) == 0) {
            std::string server_info = argv[i] + 18;
            size_t colon_pos = server_info.find(':');
            if (colon_pos != std::string::npos) {
                graphite_server = server_info.substr(0, colon_pos);
                graphite_port = parse_int(server_info.substr(colon_pos + 1), "graphite_port", 0);
            } else {
                printf("Invalid Graphite server format. Expected <ip:port>\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--monitor-only") == 0) {
            monitor_only = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strncmp(argv[i], "--generate-config", 17) == 0 || strcmp(argv[i], "--force") == 0) {
            // Already processed
        } else {
            printf("Unknown parameter: %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }

    if (!validate_settings()) {
        return 1;
    }

    // Build drive list. In auto mode it is refreshed every cycle, so drives
    // that are hot-plugged or enumerate late are picked up without a restart.
    const bool auto_mode = auto_detect_drives || drive_list.empty();
    std::vector<std::string> drives;

    if (auto_mode) {
        std::vector<DriveInfo> detected_drives = detect_drives();

        if (detected_drives.empty()) {
            printf("Error: No drives detected. Please specify drives manually with --drive_list\n");
            return 1;
        }

        printf("Auto-detected %zu drive(s):\n", detected_drives.size());
        for (const auto &drive : detected_drives) {
            drives.push_back(drive.name);
            printf("  - %s (%s)\n", drive.name.c_str(), drive.type.c_str());
        }
    } else {
        drives = split_drive_names(drive_list);

        if (drives.empty()) {
            printf("Error: No drives specified.\n");
            return 1;
        }

        // Drive names end up in shell commands — reject anything suspicious
        for (const auto &drive : drives) {
            if (!is_valid_drive_name(drive)) {
                printf("Error: invalid drive name '%s' (only alphanumeric names allowed)\n", drive.c_str());
                return 1;
            }
        }

        printf("Monitoring %zu manually specified drive(s):\n", drives.size());
        for (const auto &drive : drives) {
            printf("  - %s\n", drive.c_str());
        }
    }

    // Print configuration summary
    if (debug) {
        printf("\nConfiguration:\n");
        printf("  Interval: %ds\n", interval);
        printf("  CPU Temp Offset: %d°C\n", cpu_temp_offset);
        printf("  Fan curve:\n");
        printf("    Below %d°C -> %d PWM (%.0f%%) [minimum]\n", temp_low, fan_min, (fan_min/255.0)*100);
        printf("    At %d°C    -> %d PWM (%.0f%%) [start ramping]\n", temp_low, fan_start, (fan_start/255.0)*100);
        printf("    At %d°C    -> %d PWM (%.0f%%) [full speed]\n", temp_high, fan_max, (fan_max/255.0)*100);
        if (!graphite_server.empty()) {
            printf("  Graphite: %s:%d\n", graphite_server.c_str(), graphite_port);
        }
        printf("\n");
    }

    // Stop signals end the main loop instead of killing the process, so the
    // fans can be put in a safe state on the way out. No SA_RESTART: blocking
    // calls return early.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    uint8_t pwm = fan_min;

    if (monitor_only) {
        printf("Monitor mode: temperatures and computed fan speed only, hardware untouched.\n");
    } else {
        // Obtain access to IO ports
        if (iopl(3) != 0) {
            printf("Error: Failed to get IO port access. Are you running as root?\n");
            return 1;
        }

        // Enter Super I/O configuration mode
        outb(0x87, port);
        outb(0x01, port);
        outb(0x55, port);
        outb(0x55, port);

        // Only touch the EC of an ITE chip (IT86xx / IT87xx, e.g. IT8613E, IT8772E).
        // Without one, the reads return 0xFF/0x00 and the PWM writes below
        // would land on unrelated I/O ports.
        uint16_t chip_id = (uint16_t)((ioread(0x20) << 8) | ioread(0x21));
        if ((chip_id >> 8) != 0x86 && (chip_id >> 8) != 0x87) {
            printf("Error: no supported ITE Super I/O chip found at port 0x%02x (chip ID 0x%04x)\n", port, chip_id);
            return 1;
        }

        // Set LDN = 4 to access environment registers
        iowrite(0x07, 0x04);

        // Activate environment controller (EC)
        iowrite(0x30, 0x01);

        // Read EC bar
        ecbar = (ioread(0x60) << 8) + ioread(0x61);
        if (ecbar == 0x0000 || ecbar == 0xFFFF) {
            printf("Error: invalid EC base address 0x%04x (chip ID 0x%04x)\n", ecbar, chip_id);
            return 1;
        }
        printf("Found ITE chip IT%04X, EC base address 0x%04x\n", chip_id, ecbar);

        // The kernel driver uses the same EC index/data ports without any
        // shared lock, so concurrent access can redirect a PWM write
        if (file_exists("/sys/module/it87")) {
            printf("Warning: kernel module it87 is loaded and drives the same fan controller registers.\n"
                   "         Unload it (modprobe -r it87) to avoid conflicting register access.\n");
        }

        // Initialize the PWM value
        set_fan_pwm(pwm);

        // Set software operation
        ecwrite(0x16, 0x00);
        ecwrite(0x17, 0x00);
    }

    std::vector<int> cputemp_values(cputemp_max_values, 0);  // Store last N values
    int cputemp_index = 0;  // Circular index
    int cputemp_count = 0;  // Number of values stored
    int cputemp_sum = 0;    // Sum of stored values
    int cpu_avg_temp = 0; // Average CPU temperature

    // Graphite socket, (re)connected inside the loop
    int graphite_sockfd = -1;
    time_t graphite_next_attempt = 0;

    std::map<std::string, bool> sensor_failed; // per sensor: currently without a reading?
    bool had_valid_reading = true;

    printf("Fan control started. Monitoring %zu drives...\n", drives.size());

    while (!stop_requested)
    {
        int maxtemp = 0;
        bool any_valid = false; // did any sensor deliver a temperature this cycle?

        // Print separator in monitor/debug mode
        if (debug || monitor_only) {
            printf("----------------------------------------\n");
        }

        // Pick up drives that were added or removed since the last cycle
        if (auto_mode) {
            std::vector<std::string> current;
            for (const auto &drive : detect_drives()) current.push_back(drive.name);
            if (current != drives) {
                printf("Drive list changed, now monitoring: %s\n", join_names(current).c_str());
                drives = current;
            }
        }

        // (Re)connect Graphite if configured and not connected, with a pause
        // between attempts
        time_t now = time(NULL);
        if (!graphite_server.empty() && graphite_sockfd < 0 && now >= graphite_next_attempt) {
            graphite_sockfd = graphite_connect();
            if (graphite_sockfd < 0) graphite_next_attempt = now + GRAPHITE_RETRY_S;
        }

        // Get temperature for each drive
        for (const auto &drive : drives)
        {
            bool is_nvme_drive = is_nvme(drive);
            int temp = is_nvme_drive ? get_nvme_temperature(drive.c_str())
                                     : get_sata_temperature(drive.c_str());
            if (stop_requested) break;

            // A sleeping drive is a deliberate non-reading, not a sensor failure
            note_sensor_state(sensor_failed, "/dev/" + drive, temp != TEMP_UNAVAILABLE);

            if (temp >= 0) {
                any_valid = true;
                if (temp > maxtemp) maxtemp = temp;
            }

            if (debug || monitor_only) {
                const char *kind = is_nvme_drive ? "NVMe" : "SATA";
                if (temp >= 0) {
                    printf("Drive: /dev/%s (%s) temperature: %d°C\n", drive.c_str(), kind, temp);
                } else {
                    printf("Drive: /dev/%s (%s) temperature: %s\n", drive.c_str(), kind,
                           temp == TEMP_SLEEPING ? "standby, skipped" : "unavailable");
                }
            }

            // Send disk temperature to Graphite
            if (graphite_sockfd >= 0) {
                char message[256];
                snprintf(message, sizeof(message), "fancontrol.%s %d %ld\n", drive.c_str(), temp >= 0 ? temp : 0, time(NULL));
                send_to_graphite(graphite_sockfd, message);
            }
        }
        if (stop_requested) break;

        // Get CPU temperature (prefer sysfs, fallback to sensors command)
        int cputemp = get_cpu_temperature();
        if (stop_requested) break;
        note_sensor_state(sensor_failed, "CPU", cputemp != TEMP_UNAVAILABLE);

        if (cputemp > 0) {
            // Rolling average logic
            if (cputemp_count < cputemp_max_values) {
                // If not full, just add value
                cputemp_sum += cputemp;
                cputemp_values[cputemp_count] = cputemp;
                cputemp_count++;
            } else {
                // If full, replace oldest value
                cputemp_sum = cputemp_sum - cputemp_values[cputemp_index] + cputemp;
                cputemp_values[cputemp_index] = cputemp;
            }

            // Update circular index
            cputemp_index = (cputemp_index + 1) % cputemp_max_values;

            // Compute rolling average
            cpu_avg_temp = cputemp_sum / cputemp_count;

            // A rise applies at once, only the cool-down is smoothed. Averaging
            // alone delays the reaction to a load spike by interval * samples.
            int cpu_effective = std::max(cputemp, cpu_avg_temp);
            any_valid = true;

            // Allow CPU to be cpu_temp_offset degrees higher than drives
            if (cpu_effective - cpu_temp_offset > maxtemp) {
                maxtemp = cpu_effective - cpu_temp_offset;
            }

            if (debug || monitor_only) printf("CPU Temperature: %d°C | Rolling Avg (last %d): %d°C\n",
                            cputemp, cputemp_count, cpu_avg_temp);
        }

        // Without a single temperature the curve has nothing to work with:
        // run the fans at fan_max rather than at minimum
        if (any_valid != had_valid_reading) {
            printf(any_valid ? "Temperature readings available again, resuming fan curve\n"
                             : "Warning: no temperature reading from any sensor, running fans at fan_max\n");
            had_valid_reading = any_valid;
        }

        if (debug || monitor_only) {
            if (any_valid) printf("Max Temperature: %d°C\n", maxtemp);
            else printf("Max Temperature: unavailable\n");
        }

        if (graphite_sockfd >= 0) {
            char message[256];

            snprintf(message, sizeof(message), "fancontrol.maxtemp %d %ld\n", maxtemp, time(NULL));
            send_to_graphite(graphite_sockfd, message);
        }

        // Calculate fan speed based on temperature
        pwm = any_valid ? calculate_fan_speed(maxtemp) : fan_max;

        if (debug || monitor_only) {
            if (any_valid) {
                printf("Fan speed: temp=%d°C -> pwm=%d (%.0f%%)\n",
                       maxtemp, pwm, (pwm / 255.0) * 100);
            } else {
                printf("Fan speed: no reading -> pwm=%d (%.0f%%)\n", pwm, (pwm / 255.0) * 100);
            }
        }

        // Write new PWM (skip in monitor-only mode)
        if (!monitor_only) {
            set_fan_pwm(pwm);
        }

        // Send PWM value to Graphite if configured
        if (graphite_sockfd >= 0) {
            char message[256];

            // Send PWM value
            snprintf(message, sizeof(message), "fancontrol.pwm %d %ld\n", pwm, time(NULL));
            send_to_graphite(graphite_sockfd, message);

            // Send CPU average temperature
            snprintf(message, sizeof(message), "fancontrol.cpu_avg_temp %d %ld\n", cpu_avg_temp, time(NULL));
            send_to_graphite(graphite_sockfd, message);
        }

        // Sleep at end of loop, in slices so a stop signal is noticed promptly
        for (int slept = 0; slept < interval && !stop_requested; ++slept) {
            sleep(1);
        }
    }

    // Nothing adjusts the fans after this point, so leave them at full speed
    if (!monitor_only) {
        set_fan_pwm(255);
        printf("Stopping: fans set to full speed.\n");
    }
    if (graphite_sockfd >= 0) close(graphite_sockfd);
    return 0;
}
#endif // FANCONTROL_NO_MAIN
