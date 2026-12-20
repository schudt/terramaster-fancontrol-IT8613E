// Unit tests for the pure logic in fancontrol.cpp.
// Build & run: make test

#define FANCONTROL_NO_MAIN
#include "fancontrol.cpp"

#include <cstdio>

static int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void test_trim()
{
    CHECK(trim("  hello  ") == "hello");
    CHECK(trim("\t x \r\n") == "x");
    CHECK(trim("") == "");
    CHECK(trim("   ") == "");
    CHECK(trim("nospace") == "nospace");
}

static void test_split_drive_names()
{
    auto d = split_drive_names("sda,sdb,nvme0n1");
    CHECK(d.size() == 3);
    CHECK(d[0] == "sda" && d[1] == "sdb" && d[2] == "nvme0n1");

    // Trailing comma must not produce a phantom entry (was a crash before)
    CHECK(split_drive_names("sda,sdb,").size() == 2);
    // Empty segments skipped
    CHECK(split_drive_names("sda,,sdb").size() == 2);
    // Whitespace trimmed
    d = split_drive_names(" sda , sdb ");
    CHECK(d.size() == 2 && d[0] == "sda" && d[1] == "sdb");
    // Empty input
    CHECK(split_drive_names("").empty());
    CHECK(split_drive_names(",,,").empty());
}

static void test_is_valid_drive_name()
{
    CHECK(is_valid_drive_name("sda"));
    CHECK(is_valid_drive_name("nvme0n1"));
    CHECK(!is_valid_drive_name(""));
    CHECK(!is_valid_drive_name("sda; reboot"));
    CHECK(!is_valid_drive_name("../sda"));
    CHECK(!is_valid_drive_name("sd a"));
    CHECK(!is_valid_drive_name("$(id)"));
}

static void test_parse_int()
{
    CHECK(parse_int("42", "test", 0) == 42);
    CHECK(parse_int("-5", "test", 0) == -5);
    // Garbage falls back instead of throwing
    CHECK(parse_int("abc", "test", 7) == 7);
    CHECK(parse_int("", "test", 9) == 9);
}

static void test_calculate_fan_speed()
{
    temp_low = 35; temp_high = 50;
    fan_min = 80; fan_start = 100; fan_max = 255;

    CHECK(calculate_fan_speed(0) == 80);     // far below -> fan_min
    CHECK(calculate_fan_speed(35) == 80);    // at temp_low -> fan_min (<=)
    CHECK(calculate_fan_speed(50) == 255);   // at temp_high -> fan_max
    CHECK(calculate_fan_speed(90) == 255);   // above -> fan_max

    int mid = calculate_fan_speed(42);       // interpolated, monotonic
    CHECK(mid > 100 && mid < 255);
    CHECK(calculate_fan_speed(43) >= mid);

    // 8-bit clamp: out-of-range settings must not wrap the PWM register
    fan_max = 300;
    CHECK(calculate_fan_speed(90) == 255);
    fan_min = -20;
    CHECK(calculate_fan_speed(0) == 0);
    fan_min = 80; fan_max = 255;
}

static void test_validate_settings()
{
    // Valid defaults
    interval = 10; cputemp_max_values = 10;
    temp_low = 35; temp_high = 50;
    fan_min = 80; fan_start = 100; fan_max = 255;
    graphite_server.clear(); graphite_port = 0;
    CHECK(validate_settings());

    interval = 0;
    CHECK(!validate_settings());
    interval = 10;

    cputemp_max_values = 0; // was a division-by-zero crash before
    CHECK(!validate_settings());
    cputemp_max_values = 10;

    temp_high = temp_low; // was a division-by-zero in the curve before
    CHECK(!validate_settings());
    temp_high = 50;

    fan_max = 300; // was a uint8_t wraparound before
    CHECK(!validate_settings());
    fan_max = 255;

    fan_start = 200; fan_max = 100;
    CHECK(!validate_settings());
    fan_start = 100; fan_max = 255;

    graphite_server = "192.168.1.1"; graphite_port = 0;
    CHECK(!validate_settings());
    graphite_port = 2003;
    CHECK(validate_settings());
    graphite_server.clear(); graphite_port = 0;
}

static void test_parse_config_file()
{
    const char *path = "/tmp/fancontrol_test.conf";
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) return;
    fprintf(f,
            "# comment\n"
            "[general]\n"
            "interval = 20\n"
            "bogus_number = abc\n"
            "[fan_curve]\n"
            "temp_low = 30\n"
            "temp_high = 55\n"
            "fan_max = notanumber\n"   // must not crash, keeps previous value
            "[drives]\n"
            "drive_list = \"sda, sdb\"\n"
            "[graphite]\n"
            "graphite_server = 10.0.0.1:2003\n");
    fclose(f);

    interval = 10; temp_low = 35; temp_high = 50; fan_max = 255;
    auto_detect_drives = true;
    std::string drive_list;

    CHECK(parse_config_file(path, drive_list));
    CHECK(interval == 20);
    CHECK(temp_low == 30);
    CHECK(temp_high == 55);
    CHECK(fan_max == 255);            // invalid value fell back, no crash
    CHECK(drive_list == "sda, sdb");  // quotes stripped
    CHECK(!auto_detect_drives);       // manual list disables auto-detect
    CHECK(graphite_server == "10.0.0.1");
    CHECK(graphite_port == 2003);

    remove(path);
    graphite_server.clear(); graphite_port = 0;
}

static void test_is_nvme()
{
    CHECK(is_nvme("nvme0n1"));
    CHECK(is_nvme("nvme10n2"));
    CHECK(!is_nvme("sda"));
    CHECK(!is_nvme("xnvme"));
}

static void test_parse_bool()
{
    CHECK(parse_bool("true", "t", false));
    CHECK(parse_bool("True", "t", false));
    CHECK(parse_bool("YES", "t", false));
    CHECK(parse_bool("on", "t", false));
    CHECK(parse_bool("1", "t", false));
    CHECK(!parse_bool("false", "t", true));
    CHECK(!parse_bool("Off", "t", true));
    CHECK(!parse_bool("0", "t", true));
    // Unknown spellings keep the previous value instead of turning it off
    CHECK(parse_bool("enabled", "t", true));
    CHECK(!parse_bool("enabled", "t", false));
    CHECK(parse_bool("", "t", true));
}

static void test_clean_value()
{
    CHECK(clean_value("  80  ") == "80");
    CHECK(clean_value("80      # ~31% - minimum speed") == "80");
    CHECK(clean_value("true ; note") == "true");
    CHECK(clean_value("\"sda, sdb\"") == "sda, sdb");
    CHECK(clean_value("'sda' # trailing") == "sda");
    CHECK(clean_value("10.0.0.1:2003") == "10.0.0.1:2003");
    CHECK(clean_value("# only a comment") == "");
    CHECK(clean_value("") == "");
}

static void test_config_bools_and_unknown_keys()
{
    const char *path = "/tmp/fancontrol_test_bools.conf";
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) return;
    fprintf(f,
            "include_nvme = True   # inline comment\n"
            "include_hdd = off\n"
            "respect_standby = maybe\n"   // invalid: keeps previous value
            "temp_hgih = 80\n"            // typo: warned about, ignored
            "fan_min = 60      # quiet\n");
    fclose(f);

    include_nvme = false; include_hdd = true; respect_standby = true;
    temp_high = 50; fan_min = 80;
    std::string drive_list;

    CHECK(parse_config_file(path, drive_list));
    CHECK(include_nvme);
    CHECK(!include_hdd);
    CHECK(respect_standby);
    CHECK(temp_high == 50);
    CHECK(fan_min == 60);

    remove(path);
    include_nvme = true; include_hdd = true; fan_min = 80;

    CHECK(!parse_config_file("/nonexistent/fancontrol.conf", drive_list));
}

static void test_parse_smartctl_temperature()
{
    const char *ata =
        "ID# ATTRIBUTE_NAME          FLAG     VALUE WORST THRESH TYPE      UPDATED  WHEN_FAILED RAW_VALUE\n"
        "  9 Power_On_Hours          0x0032   085   085   000    Old_age   Always       -       11234\n"
        "190 Airflow_Temperature_Cel 0x0022   068   055   040    Old_age   Always       -       32 (Min/Max 20/45)\n"
        "194 Temperature_Celsius     0x0022   115   098   000    Old_age   Always       -       35\n";
    CHECK(parse_smartctl_temperature(ata) == 35); // 194 preferred over 190

    const char *only_190 =
        "190 Airflow_Temperature_Cel 0x0022   068   055   040    Old_age   Always       -       41 (Min/Max 20/45)\n";
    CHECK(parse_smartctl_temperature(only_190) == 41);

    // Vendor-specific attribute name, same ID
    const char *intel =
        "194 Temperature_Internal    0x0022   100   100   000    Old_age   Always       -       29\n";
    CHECK(parse_smartctl_temperature(intel) == 29);

    const char *sas =
        "=== START OF READ SMART DATA SECTION ===\n"
        "Current Drive Temperature:     38 C\n"
        "Drive Trip Temperature:        65 C\n";
    CHECK(parse_smartctl_temperature(sas) == 38);

    CHECK(parse_smartctl_temperature("Device is in STANDBY mode, exit(2)\n") == TEMP_SLEEPING);
    CHECK(parse_smartctl_temperature("Device is in SLEEP mode, exit(2)\n") == TEMP_SLEEPING);
    CHECK(parse_smartctl_temperature("sh: 1: smartctl: not found\n") == TEMP_UNAVAILABLE);
    CHECK(parse_smartctl_temperature("") == TEMP_UNAVAILABLE);
}

static void write_file(const std::string &path, const char *content)
{
    FILE *f = fopen(path.c_str(), "w");
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}

static void test_read_hwmon_temp()
{
    char tmpl[] = "/tmp/fancontrol_hwmon_XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL);
    if (!root) return;
    std::string base(root);

    // Current kernels: <device>/hwmonN/temp1_input
    std::string direct = base + "/direct";
    mkdir(direct.c_str(), 0755);
    mkdir((direct + "/hwmon3").c_str(), 0755);
    write_file(direct + "/hwmon3/temp1_input", "51850\n");
    CHECK(read_hwmon_temp(direct) == 51);

    // Older layout: <device>/hwmon/hwmonN/temp1_input
    std::string nested = base + "/nested";
    mkdir(nested.c_str(), 0755);
    mkdir((nested + "/hwmon").c_str(), 0755);
    mkdir((nested + "/hwmon/hwmon1").c_str(), 0755);
    write_file(nested + "/hwmon/hwmon1/temp1_input", "60900\n");
    CHECK(read_hwmon_temp(nested) == 60);

    // No hwmon node, or no such directory
    std::string empty = base + "/empty";
    mkdir(empty.c_str(), 0755);
    CHECK(read_hwmon_temp(empty) == TEMP_UNAVAILABLE);
    CHECK(read_hwmon_temp(base + "/missing") == TEMP_UNAVAILABLE);

    CHECK(read_millidegrees(direct + "/hwmon3/temp1_input") == 51);
    CHECK(read_millidegrees(base + "/missing") == TEMP_UNAVAILABLE);

    std::string output;
    run_command("rm -rf '" + base + "'", output);
}

static void test_run_command()
{
    std::string output;
    CHECK(run_command("echo hello", output));
    CHECK(output == "hello\n");

    CHECK(run_command("printf 'a\\nb\\n' | head -1", output));
    CHECK(output == "a\n");

    // A hung command is cut off at the timeout instead of blocking the caller
    time_t start = time(NULL);
    CHECK(!run_command("sleep 30", output, 1));
    CHECK(time(NULL) - start < 5);
}

static void test_note_sensor_state()
{
    std::map<std::string, bool> failed;
    note_sensor_state(failed, "CPU", true);
    CHECK(!failed["CPU"]);
    note_sensor_state(failed, "CPU", false);
    CHECK(failed["CPU"]);
    note_sensor_state(failed, "CPU", true);
    CHECK(!failed["CPU"]);
}

static void test_generate_sample_config()
{
    const char *path = "/tmp/fancontrol_test_generated.conf";
    remove(path);

    CHECK(generate_sample_config(path, false));
    CHECK(!generate_sample_config(path, false)); // existing file is protected
    CHECK(generate_sample_config(path, true));   // unless forced

    // The generated file must parse cleanly with the current parser
    std::string drive_list;
    CHECK(parse_config_file(path, drive_list));

    remove(path);
    CHECK(!generate_sample_config("/nonexistent/dir/fancontrol.conf", false));
}

int main()
{
    test_trim();
    test_split_drive_names();
    test_is_valid_drive_name();
    test_parse_int();
    test_calculate_fan_speed();
    test_validate_settings();
    test_parse_config_file();
    test_is_nvme();
    test_parse_bool();
    test_clean_value();
    test_config_bools_and_unknown_keys();
    test_parse_smartctl_temperature();
    test_read_hwmon_temp();
    test_run_command();
    test_note_sensor_state();
    test_generate_sample_config();

    if (failures == 0) {
        printf("All tests passed.\n");
        return 0;
    }
    printf("%d test(s) FAILED.\n", failures);
    return 1;
}
