#define _GNU_SOURCE
#include <json-c/json.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <stdlib.h>
#include <stdbool.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>
#include "collect.h"

#define DEVICE_LENGTH 64 
#define PATH_LENGTH 200
// ------------------------------------------------------------
// Helpers
// ------------------------------------------------------------
static char *ltrim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

void detect_memory_type(char *out, size_t out_size) {
    if (!out_size) return;
    snprintf(out, out_size, "unknown");

    // --- 1. Try sysfs SMBIOS (bare metal + some VMs) ---
    FILE *fp = fopen("/sys/firmware/dmi/tables/DMI", "rb");
    if (fp) {
        char buf[4096];
        size_t n = fread(buf, 1, sizeof(buf), fp);
        fclose(fp);

        if (n > 0) {
            if (memmem(buf, n, "DDR5", 4)) { snprintf(out, out_size, "DDR5"); return; }
            if (memmem(buf, n, "DDR4", 4)) { snprintf(out, out_size, "DDR4"); return; }
            if (memmem(buf, n, "DDR3", 4)) { snprintf(out, out_size, "DDR3"); return; }
            if (memmem(buf, n, "LPDDR5", 6)) { snprintf(out, out_size, "LPDDR5"); return; }
            if (memmem(buf, n, "LPDDR4", 6)) { snprintf(out, out_size, "LPDDR4"); return; }
        }
    }

    // --- 2. Try dmidecode (bare metal + most VMs, not containers) ---
    fp = popen("dmidecode -t memory 2>/dev/null | grep -m1 'Type:' | grep -v Unknown", "r");
    if (fp) {
        char line[256];
        if (fgets(line, sizeof(line), fp)) {
            char *p = strstr(line, "Type:");
            if (p) {
                p += 5;
                while (*p == ' ' || *p == '\t') p++;
                p[strcspn(p, "\r\n")] = 0;
                snprintf(out, out_size, "%s", p);
                pclose(fp);
                return;
            }
        }
        pclose(fp);
    }

    // --- 3. Fallback: /proc/meminfo (works everywhere, including containers) ---
    fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "MemTotal:", 9) == 0) {
            	char *p = line + 9;      // skip "MemTotal:"
            	p = ltrim(p);            // remove leading spaces
            	/*snprintf(out, out_size, "physical (%s)", p);
            	out[strcspn(out, "\n")] = 0;*/
		p[strcspn(p, "\n")] = 0;      // remove newline BEFORE formatting
		snprintf(out, out_size, "physical (%s)", p);
            	fclose(fp);
            	return;
            }
        }
        fclose(fp);
    }

    // --- 4. Final fallback ---
    snprintf(out, out_size, "unknown");
}

static int read_first_line(const char *path, char *out, size_t max) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    if (!fgets(out, max, fp)) {
        fclose(fp);
        return 0;
    }
    out[strcspn(out, "\n")] = 0;
    fclose(fp);
    return 1;
}

static void add_if_known(struct json_object *obj,
                         const char *key,
                         const char *value)
{
    if (obj && value && *value && strcmp(value, "unknown") != 0)
        json_object_object_add(obj, key, json_object_new_string(value));
}

static void add_if_positive(struct json_object *obj,
                            const char *key,
                            int value)
{
    if (obj && value > 0)
        json_object_object_add(obj, key, json_object_new_int(value));
}

static int object_is_empty(struct json_object *obj) {
    return !obj || json_object_object_length(obj) == 0;
}

struct json_object* create_labels_json(void) {
        struct json_object *root = json_object_new_object();

        // Array under "labels"
        struct json_object *labels_array = json_object_new_array();

        // Object inside the array
        struct json_object *label_obj = json_object_new_object();
        json_object_object_add(label_obj, "environment", json_object_new_string("test"));
        json_object_object_add(label_obj, "product", json_object_new_string("microservice"));

        // Add object to array
        json_object_array_add(labels_array, label_obj);

        // return label onlys
        //return labels_array;

        // Add array to root
        json_object_object_add(root, "labels", labels_array);

        return root;
}

// ------------------------------------------------------------
// Virtualization detection
// ------------------------------------------------------------

static const char* detect_virtualization() {
    char product[256];

    if (read_first_line("/sys/class/dmi/id/product_name", product, sizeof(product))) {
        if (strstr(product, "KVM")) return "KVM";
        if (strstr(product, "VirtualBox")) return "VirtualBox";
        if (strstr(product, "VMware")) return "VMware";
        if (strstr(product, "Microsoft")) return "Hyper-V";
        if (strstr(product, "Apple")) return "Apple Virtualization";
        if (strstr(product, "QEMU")) return "QEMU";
    }

    return "BareMetal/Unknown";
}

// ------------------------------------------------------------
// Main system info collector
// ------------------------------------------------------------

struct json_object* get_system_info(bool verbose) {
    struct json_object *root = json_object_new_object();

    // ---------------- OS INFO ----------------
    struct utsname uts;
    if (!root || uname(&uts) != 0)
        return root;

    struct json_object *os = json_object_new_object();
    add_if_known(os, "sysname", uts.sysname);
    add_if_known(os, "release", uts.release);
    add_if_known(os, "version", uts.version);
    add_if_known(os, "machine", uts.machine);

    if (os && !object_is_empty(os))
        json_object_object_add(root, "os", os);
    else
        json_object_put(os);

    if (!verbose)
        return root;

    // ---------------- CPU INFO ----------------
    FILE *fp = fopen("/proc/cpuinfo", "r");
    char line[512];
    char model[256] = "unknown";
    char vendor[128] = "unknown";
    int cores = 0;

    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    strncpy(model, colon + 2, sizeof(model)-1);
                    model[strcspn(model, "\n")] = 0;
                }
            }
            if (strncmp(line, "vendor_id", 9) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    strncpy(vendor, colon + 2, sizeof(vendor)-1);
                    vendor[strcspn(vendor, "\n")] = 0;
                }
            }
            if (strncmp(line, "processor", 9) == 0) {
                cores++;
            }
        }
        fclose(fp);
    }

    struct json_object *cpu = json_object_new_object();
    add_if_known(cpu, "model", model);
    add_if_known(cpu, "vendor", vendor);
    add_if_positive(cpu, "cores", cores);

    if ((!object_is_empty(cpu)))
        json_object_object_add(root, "cpu", cpu);
    else
        json_object_put(cpu);

    // ---------------- MEMORY TYPE ----------------
    /*char memtype[128] = "unknown";
    read_first_line("/sys/devices/system/memory/memory0/uevent", memtype, sizeof(memtype));

    struct json_object *memory = json_object_new_object();
    add_if_known(memory, "type", memtype);

    if ((!object_is_empty(memory)))
        json_object_object_add(root, "memory", memory);
    else
        json_object_put(memory);*/
    // ---------------- MEMORY TYPE ----------------
    char memtype[128];
    detect_memory_type(memtype, sizeof(memtype));

    struct json_object *memory = json_object_new_object();
    add_if_known(memory, "type", memtype);

    if ((!object_is_empty(memory)))
        json_object_object_add(root, "memory", memory);
    else
        json_object_put(memory);


    // ---------------- DISKS ----------------
    struct json_object *disks = json_object_new_array();
    DIR *dir = opendir("/sys/block");

    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            //if ((entry->d_name[0] == '.') || (strncmp(entry->d_name, "loop", 4) == 0)) continue;
            if (entry->d_name[0] == '.') continue;
            if (strncmp(entry->d_name, "loop", 4) == 0) continue;
            if (strncmp(entry->d_name, "ram", 3) == 0) continue;
            if (strncmp(entry->d_name, "vd", 2) == 0) continue;   // optional

            char model_path[256];
            char rot_path[256];
            char model[256] = "unknown";
            char rot[8] = "1";

            snprintf(model_path, sizeof(model_path),
                     "/sys/block/%.*s/device/model", DEVICE_LENGTH, entry->d_name);
            snprintf(rot_path, sizeof(rot_path),
                     "/sys/block/%.*s/queue/rotational", DEVICE_LENGTH, entry->d_name);
            read_first_line(model_path, model, sizeof(model));
            read_first_line(rot_path, rot, sizeof(rot));

            const char *type = strcmp(rot, "0") == 0 ? "SSD/NVMe" : "HDD";

            struct json_object *disk = json_object_new_object();
            add_if_known(disk, "name", entry->d_name);
            add_if_known(disk, "model", model);
            add_if_known(disk, "type", type);

            if (disks && !object_is_empty(disk))
                json_object_array_add(disks, disk);
            else
                json_object_put(disk);
        }
        closedir(dir);
    }

    if (disks && json_object_array_length(disks) > 0)
        json_object_object_add(root, "disks", disks);
    else
        json_object_put(disks);

    // ---------------- BIOS ----------------
    char bios_vendor[128] = "unknown";
    char bios_version[128] = "unknown";

    read_first_line("/sys/class/dmi/id/bios_vendor", bios_vendor, sizeof(bios_vendor));
    read_first_line("/sys/class/dmi/id/bios_version", bios_version, sizeof(bios_version));

    struct json_object *bios = json_object_new_object();
    add_if_known(bios, "vendor", bios_vendor);
    add_if_known(bios, "version", bios_version);

    if ((!object_is_empty(bios)))
        json_object_object_add(root, "bios", bios);
    else
        json_object_put(bios);

    // ---------------- BOARD ----------------
    char board_vendor[128] = "unknown";
    char board_name[128] = "unknown";

    read_first_line("/sys/class/dmi/id/board_vendor", board_vendor, sizeof(board_vendor));
    read_first_line("/sys/class/dmi/id/board_name", board_name, sizeof(board_name));

    struct json_object *board = json_object_new_object();
    add_if_known(board, "vendor", board_vendor);
    add_if_known(board, "name", board_name);

    if ((!object_is_empty(board)))
        json_object_object_add(root, "board", board);
    else
        json_object_put(board);

    // ---------------- CHASSIS ----------------
    char chassis_type[DEVICE_LENGTH] = "unknown";
    read_first_line("/sys/class/dmi/id/chassis_type", chassis_type, sizeof(chassis_type));

    struct json_object *chassis = json_object_new_object();
    add_if_known(chassis, "type", chassis_type);

    if ((!object_is_empty(chassis)))
        json_object_object_add(root, "chassis", chassis);
    else
        json_object_put(chassis);

    // ---------------- VIRTUALIZATION ----------------
    const char *virt = detect_virtualization();
    if ((strcmp(virt, "BareMetal/Unknown") != 0))
        json_object_object_add(root, "virtualization", json_object_new_string(virt));

    // ---------------- GPU ----------------
    DIR *drm = opendir("/sys/class/drm");
    if (drm) {
        struct dirent *entry;
        while ((entry = readdir(drm))) {
            if (strncmp(entry->d_name, "card", 4) != 0) continue;

            char vendor_path[256];
            char device_path[256];
            char driver_link[256];
            char vendor[32] = "unknown";
            char device[32] = "unknown";
            char driver[128] = "unknown";

            snprintf(vendor_path, sizeof(vendor_path),
                 "/sys/class/drm/%.*s/device/vendor", DEVICE_LENGTH, entry->d_name);
            snprintf(device_path, sizeof(device_path),
                 "/sys/class/drm/%.*s/device/device", DEVICE_LENGTH, entry->d_name);

            read_first_line(vendor_path, vendor, sizeof(vendor));
            read_first_line(device_path, device, sizeof(device));

            // driver is a symlink: /sys/class/drm/cardX/device/driver -> .../DRIVER
            snprintf(driver_link, sizeof(driver_link),
                 "/sys/class/drm/%.*s/device/driver", DEVICE_LENGTH, entry->d_name);
            ssize_t len = readlink(driver_link, driver, sizeof(driver) - 1);
            if (len > 0) {
                driver[len] = '\0';
                // keep only basename
                char *slash = strrchr(driver, '/');
                if (slash) memmove(driver, slash + 1, strlen(slash));
            } else {
                strcpy(driver, "unknown");
            }

            struct json_object *gpu = json_object_new_object();
            add_if_known(gpu, "vendor", vendor);
            add_if_known(gpu, "device", device);
            add_if_known(gpu, "driver", driver);

            if ((!object_is_empty(gpu)))
                json_object_object_add(root, "gpu", gpu);
            else
                json_object_put(gpu);

            break; // only first GPU
        }
        closedir(drm);
    }

    // ---------------- PCI DEVICES ----------------
    struct json_object *pci_array = json_object_new_array();
    DIR *pcidir = opendir("/sys/bus/pci/devices");

    if (pcidir) {
        struct dirent *entry;
        while ((entry = readdir(pcidir))) {
            if (entry->d_name[0] == '.') continue;

            char base[256];
            snprintf(base, sizeof(base), "/sys/bus/pci/devices/%.*s", DEVICE_LENGTH, entry->d_name);

            char vendor_path[256];
            char device_path[256];
            char class_path[256];
            char vendor[32] = "unknown";
            char device[32] = "unknown";
            char classcode[32] = "unknown";

            snprintf(vendor_path, sizeof(vendor_path), "%.*s/vendor",PATH_LENGTH, base);
            snprintf(device_path, sizeof(device_path), "%.*s/device", PATH_LENGTH, base);
            snprintf(class_path, sizeof(class_path), "%.*s/class", PATH_LENGTH, base);

            read_first_line(vendor_path, vendor, sizeof(vendor));
            read_first_line(device_path, device, sizeof(device));
            read_first_line(class_path, classcode, sizeof(classcode));

            struct json_object *pci = json_object_new_object();
            add_if_known(pci, "address", entry->d_name);
            add_if_known(pci, "vendor", vendor);
            add_if_known(pci, "device", device);
            add_if_known(pci, "class", classcode);

            if (pci_array && !object_is_empty(pci))
                json_object_array_add(pci_array, pci);
            else
                json_object_put(pci);
        }
        closedir(pcidir);
    }

    if (pci_array && json_object_array_length(pci_array) > 0)
        json_object_object_add(root, "pci", pci_array);
    else
        json_object_put(pci_array);

    // ---------------- USB CONTROLLERS ----------------
    struct json_object *usb_array = json_object_new_array();
    DIR *usbdir = opendir("/sys/bus/usb/devices");

    if (usbdir) {
        struct dirent *entry;
        while ((entry = readdir(usbdir))) {
            if (entry->d_name[0] == '.') continue;

            char base[256];
            snprintf(base, sizeof(base), "/sys/bus/usb/devices/%.*s", DEVICE_LENGTH, entry->d_name);

            char vendor_path[256];
            char product_path[256];
            char class_path[256];
            char vendor[32] = "unknown";
            char product[32] = "unknown";
            char classcode[32] = "unknown";

            snprintf(vendor_path, sizeof(vendor_path), "%.*s/idVendor", PATH_LENGTH, base);
            snprintf(product_path, sizeof(product_path), "%.*s/idProduct", PATH_LENGTH, base);
            snprintf(class_path, sizeof(class_path), "%.*s/bDeviceClass", PATH_LENGTH, base);

            if (!read_first_line(class_path, classcode, sizeof(classcode)))
                continue;

            read_first_line(vendor_path, vendor, sizeof(vendor));
            read_first_line(product_path, product, sizeof(product));

            struct json_object *usb = json_object_new_object();
            add_if_known(usb, "path", entry->d_name);
            add_if_known(usb, "vendor", vendor);
            add_if_known(usb, "product", product);
            add_if_known(usb, "class", classcode);

            if (usb_array && !object_is_empty(usb))
                json_object_array_add(usb_array, usb);
            else
                json_object_put(usb);
        }
        closedir(usbdir);
    }

    if (usb_array && json_object_array_length(usb_array) > 0)
        json_object_object_add(root, "usb", usb_array);
    else
        json_object_put(usb_array);

    // ---------------- NETWORK ----------------
    struct json_object *net_array = json_object_new_array();
    DIR *netdir = opendir("/sys/class/net");

    if (netdir) {
        struct dirent *entry;
        while ((entry = readdir(netdir))) {
            if (entry->d_name[0] == '.') continue;
            if (strcmp(entry->d_name, "lo") == 0) continue;

            char base[256];
            snprintf(base, sizeof(base), "/sys/class/net/%.*s", DEVICE_LENGTH, entry->d_name);

            char vendor_path[256];
            char device_path[256];
            char uevent_path[256];
            char vendor[32] = "unknown";
            char device[32] = "unknown";
            char iftype[DEVICE_LENGTH] = "unknown";

            snprintf(vendor_path, sizeof(vendor_path), "%.*s/device/vendor", PATH_LENGTH, base);
            snprintf(device_path, sizeof(device_path), "%.*s/device/device", PATH_LENGTH, base);
            snprintf(uevent_path, sizeof(uevent_path), "%.*s/uevent", PATH_LENGTH, base);

            read_first_line(vendor_path, vendor, sizeof(vendor));
            read_first_line(device_path, device, sizeof(device));

            FILE *uf = fopen(uevent_path, "r");
            if (uf) {
                char line[256];
                while (fgets(line, sizeof(line), uf)) {
                    if (strncmp(line, "DEVTYPE=", 8) == 0) {
                        char *val = line + 8;
                        val[strcspn(val, "\n")] = 0;
                        //strncpy(iftype, val, sizeof(iftype) - 1);
                        snprintf(iftype, sizeof(iftype), "%.*s", (int)sizeof(iftype) - 1, val);
                        break;
                    }
                }
                fclose(uf);
            }

            struct json_object *iface = json_object_new_object();
            add_if_known(iface, "name", entry->d_name);
            add_if_known(iface, "vendor", vendor);
            add_if_known(iface, "device", device);
            add_if_known(iface, "type", iftype);

           if (net_array && !object_is_empty(iface))
                json_object_array_add(net_array, iface);
           else
                json_object_put(iface);
        }
        closedir(netdir);
    }

    if (net_array && json_object_array_length(net_array) > 0)
        json_object_object_add(root, "network", net_array);
    else
        json_object_put(net_array);

    return root;
}

typedef struct {
    char *label;
    char *value;
    const char *unit;
    char *limits[4];
} PerfMetric;

static bool perf_separator(char ch)
{
    return isspace((unsigned char)ch) || ch == ',';
}

static bool numeric_text(const char *text, char **end)
{
    errno = 0;
    double number = strtod(text, end);
    return *end != text && errno != ERANGE && isfinite(number);
}

static bool valid_limit(const char *text, bool allow_range)
{
    if (!text || !*text)
        return false;
    char *end;
    if (allow_range && *text == '@')
        ++text;
    if (allow_range && (*text == ':' || *text == '~')) {
        end = (char *)text;
        if (*end == '~')
            ++end;
    } else if (!numeric_text(text, &end)) {
        return false;
    }
    if (!*end)
        return end != text && *text != '~';
    if (!allow_range || *end != ':')
        return false;
    ++end;
    return !*end || (numeric_text(end, &end) && !*end);
}

static const char *metric_unit(const char *unit)
{
    static const char *const units[] = {"s", "ms", "us", "B", "KB", "MB", "GB", "TB", "c"};
    if (strcmp(unit, "%") == 0)
        return "percent";
    for (size_t i = 0; i < sizeof units / sizeof units[0]; ++i) {
        if (strcmp(unit, units[i]) == 0)
            return units[i];
    }
    return NULL;
}

/* Parses one label, leaving cursor just after '=' on success. */
static char *read_metric_label(char **cursor)
{
    char *text = *cursor;
    char *label = text;
    if (*text == '\'') {
        label = ++text;
        char *out = label;
        while (*text) {
            if (*text == '\'') {
                if (text[1] != '\'')
                    break;
                ++text;
            }
            *out++ = *text++;
        }
        if (*text != '\'') {
            *cursor = text;
            return NULL;
        }
        ++text;
        *out = '\0';
    } else {
        while (*text && *text != '=' && !perf_separator(*text))
            ++text;
    }
    if (*text != '=') {
        *cursor = text;
        return NULL;
    }
    *text++ = '\0';
    *cursor = text;
    return *label ? label : NULL;
}

static bool next_metric(char **cursor, PerfMetric *metric)
{
    char *text = *cursor;
    while (*text) {
        if (perf_separator(*text)) {
            ++text;
            continue;
        }
        char *label = read_metric_label(&text);
        if (!label)
            continue;

        char *sample = text;
        while (*text && !perf_separator(*text))
            ++text;
        if (*text)
            *text++ = '\0';

        PerfMetric candidate = {.label = label, .value = sample};
        char *remaining = strchr(sample, ';');
        for (size_t i = 0; remaining && i < 4; ++i) {
            *remaining++ = '\0';
            candidate.limits[i] = remaining;
            remaining = strchr(remaining, ';');
        }
        if (remaining)
            continue;

        char *unit;
        if (*sample == 'U')
            unit = sample + 1;
        else if (!numeric_text(sample, &unit))
            continue;

        candidate.unit = metric_unit(unit);
        if (*unit && !candidate.unit)
            continue;
        *unit = '\0';
        *metric = candidate;
        *cursor = text;
        return true;
    }
    *cursor = text;
    return false;
}

static bool add_metric_string(struct json_object *object, const char *key, const char *value)
{
    struct json_object *field = json_object_new_string(value);
    if (!field)
        return false;
    if (json_object_object_add(object, key, field) == 0)
        return true;
    json_object_put(field);
    return false;
}

static struct json_object *metric_json(const PerfMetric *metric)
{
    static const char *const limits[] = {"warn", "crit", "min", "max"};
    struct json_object *object = json_object_new_object();
    if (!object)
        return NULL;
    bool ok = add_metric_string(object, "value", metric->value) &&
              (!metric->unit || add_metric_string(object, "unit", metric->unit));
    for (size_t i = 0; ok && i < 4; ++i) {
        if (valid_limit(metric->limits[i], i < 2))
            ok = add_metric_string(object, limits[i], metric->limits[i]);
    }
    if (ok)
        return object;
    json_object_put(object);
    return NULL;
}

struct json_object *parse_perfdata(const char *output)
{
    const char *separator = output ? strchr(output, '|') : NULL;
    if (!separator)
        return NULL;
    char *buffer = strdup(separator + 1);
    struct json_object *metrics = json_object_new_object();
    if (!buffer || !metrics)
        goto fail;

    char *cursor = buffer;
    PerfMetric metric;
    while (next_metric(&cursor, &metric)) {
        struct json_object *object = metric_json(&metric);
        if (!object || json_object_object_add(metrics, metric.label, object) != 0) {
            json_object_put(object);
            goto fail;
        }
    }
    free(buffer);
    return metrics;

fail:
    free(buffer);
    json_object_put(metrics);
    return NULL;
}

static void write_label_value(FILE *file, const char *value)
{
    for (const char *p = value; *p; ++p) {
        if (*p == '\n') {
            fputs("\\n", file);
        } else {
            if (*p == '"' || *p == '\\')
                fputc('\\', file);
            fputc((unsigned char)*p, file);
        }
    }
}

static void metric_name(FILE *file, const char *name, bool lower, bool allow_colon)
{
    for (const char *p = name; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '/' || ch == '[' || ch == ']')
            continue;
        bool valid = isalnum(ch) || ch == '_' || (allow_colon && ch == ':');
        fputc(valid ? (lower ? tolower(ch) : ch) : '_', file);
    }
}

static void qualified_name(FILE *file, const char *prefix, const char *name)
{
    if (!isalpha((unsigned char)*prefix) && *prefix != '_' && *prefix != ':')
        fputc('_', file);
    metric_name(file, prefix, false, true);
    fputc('_', file);
    metric_name(file, name, true, true);
}

static void labels_start(FILE *file, const char *hostname)
{
    fputs("{hostname=\"", file);
    write_label_value(file, hostname);
    fputc('"', file);
}

static void write_result_metric(FILE *file, const char *prefix, const char *hostname,
                                const char *name, const char *description, const char *output,
                                int status, bool perfdata)
{
    qualified_name(file, prefix, name);
    labels_start(file, hostname);
    if (perfdata) {
        fputs(", service=\"", file);
        write_label_value(file, description);
        fputs("\", value=\"", file);
    } else {
        fputs(", ", file);
        if (!isalpha((unsigned char)*name) && *name != '_')
            fputc('_', file);
        metric_name(file, name, true, false);
        fputs("_result=\"", file);
    }
    write_label_value(file, output);
    fprintf(file, "\"} %d\n", status);
}

int write_plugin_metrics(FILE *file, const char *prefix, const char *hostname,
                         const char *name, const char *description, const char *output,
                         int status, bool perfdata)
{
    const char *separator = perfdata ? strchr(output, '|') : NULL;
    if (!separator) {
        write_result_metric(file, prefix, hostname, name, description, output, status, perfdata);
        return ferror(file) ? -1 : 0;
    }

    char *buffer = strdup(separator + 1);
    if (!buffer)
        return -1;
    char *cursor = buffer;
    PerfMetric metric;
    while (next_metric(&cursor, &metric)) {
        if (strcmp(metric.value, "U") == 0)
            continue;
        qualified_name(file, prefix, name);
        fputc('_', file);
        metric_name(file, metric.label, true, true);
        labels_start(file, hostname);
        fputs(", service=\"", file);
        write_label_value(file, description);
        fputs("\", key=\"", file);
        /* Keep the established lowercase, slash-free key. */
        for (char *p = metric.label; *p; ++p)
            *p = (char)tolower((unsigned char)*p);
        char *out = metric.label;
        for (const char *p = metric.label; *p; ++p) {
            if (*p != '/')
                *out++ = *p;
        }
        *out = '\0';
        write_label_value(file, metric.label);
        fprintf(file, "\"} %s\n", metric.value);
    }
    free(buffer);
    return ferror(file) ? -1 : 0;
}
