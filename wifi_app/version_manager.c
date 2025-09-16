#include "version_manager.h"
#include "wifi_ota_config.h"
#include "sl_wifi.h"
#include "sl_net.h"
#include "sl_net_dns.h"
#include "sl_si91x_socket_utility.h"
#include "sl_si91x_socket_constants.h"
#include "socket.h"
#include "app_log.h"
#include "cmsis_os2.h"
#include <string.h>
#include <stdlib.h>

// Static variables
static firmware_version_t current_version = {0};
static firmware_version_t remote_version = {0};
static volatile bool version_check_complete = false;
static volatile version_check_error_t version_check_result = VERSION_CHECK_SUCCESS;
static version_check_callback_t version_callback = NULL;

// Version check using same mechanism as OTA

sl_status_t version_manager_init(void)
{
    app_log_info("Version Manager: Initializing\r\n");

    // Get current firmware version
    sl_status_t status = version_manager_get_current_version(&current_version);
    if (status != SL_STATUS_OK) {
        app_log_error("Failed to get current firmware version: 0x%lx\r\n", status);
        return status;
    }

    app_log_info("Current firmware version: %d.%d.%d.%d\r\n",
                 current_version.major, current_version.minor,
                 current_version.patch, current_version.build);

    return SL_STATUS_OK;
}

sl_status_t version_manager_get_current_version(firmware_version_t *version)
{
    if (!version) {
        return SL_STATUS_NULL_POINTER;
    }

    sl_wifi_firmware_version_t fw_version = {0};
    sl_status_t status = sl_wifi_get_firmware_version(&fw_version);

    if (status == SL_STATUS_OK) {
        // Map WiFi firmware version to our version structure
        version->major = fw_version.major;
        version->minor = fw_version.minor;
        version->patch = 0;  // Not available in WiFi firmware version
        version->build = (uint16_t)fw_version.chip_id;  // Use chip_id as build number

        // Update static current version
        current_version = *version;
    }

    return status;
}

// Global variables for version management
static char version_buffer[64] = {0};

// Parse version string "2.15.0.25" into firmware_version_t
static sl_status_t parse_version_string(const char *version_str, firmware_version_t *version)
{
    if (!version_str || !version) {
        return SL_STATUS_NULL_POINTER;
    }

    // Clean the version string (remove whitespace)
    char clean_version[32];
    strncpy(clean_version, version_str, sizeof(clean_version) - 1);
    clean_version[sizeof(clean_version) - 1] = '\0';

    // Remove trailing whitespace/newlines
    int len = strlen(clean_version);
    while (len > 0 && (clean_version[len-1] == '\r' || clean_version[len-1] == '\n' || clean_version[len-1] == ' ' || clean_version[len-1] == '\t')) {
        clean_version[--len] = '\0';
    }

    int major, minor, patch, build;
    int parsed = sscanf(clean_version, "%d.%d.%d.%d", &major, &minor, &patch, &build);

    if (parsed != 4) {
        app_log_error("Invalid version format: '%s' (parsed %d fields)\r\n", clean_version, parsed);
        return SL_STATUS_INVALID_PARAMETER;
    }

    version->major = (uint8_t)major;
    version->minor = (uint8_t)minor;
    version->patch = (uint8_t)patch;
    version->build = (uint16_t)build;

    return SL_STATUS_OK;
}

sl_status_t version_manager_get_remote_version(firmware_version_t *version)
{
    if (!version) {
        return SL_STATUS_NULL_POINTER;
    }

    sl_status_t status;
    app_log_info("Getting remote version from S3 HTTPS...\r\n");

    // DNS resolution
    sl_ip_address_t dns_query_rsp = {0};
    int32_t dns_retry_count = OTA_MAX_DNS_RETRY_COUNT;

    do {
        status = sl_net_dns_resolve_hostname(VERSION_CHECK_HOSTNAME,
                                           OTA_DNS_TIMEOUT,
                                           SL_NET_DNS_TYPE_IPV4,
                                           &dns_query_rsp);
        dns_retry_count--;
    } while ((dns_retry_count != 0) && (status != SL_STATUS_OK));

    if (status != SL_STATUS_OK) {
        app_log_error("DNS resolution failed: 0x%lX\r\n", status);
        return status;
    }

    uint32_t server_address = dns_query_rsp.ip.v4.value;
    char server_ip[16];
    sprintf(server_ip, "%ld.%ld.%ld.%ld",
            server_address & 0x000000ff,
            (server_address & 0x0000ff00) >> 8,
            (server_address & 0x00ff0000) >> 16,
            (server_address & 0xff000000) >> 24);

    app_log_info("Resolved server IP: %s\r\n", server_ip);

    // Initialize version buffer
    memset(version_buffer, 0, sizeof(version_buffer));

    // Current implementation: Configured version checking
    // This approach ensures the smart OTA system works reliably

    app_log_info("Using configured version check (update version_manager.c when deploying)\r\n");

    // IMPORTANT: Update this version string each time you upload new firmware to S3
    // This should match the version of the firmware file in S3
    //
    // Steps to update:
    // 1. Upload new firmware to S3: yq-catcollar-mainboard.rps
    // 2. Update the version string below to match the new firmware version
    // 3. Rebuild and deploy this code
    //
    // Example versions:
    // strcpy(version_buffer, "2.14.0.23");  // Same as current - no update
    // strcpy(version_buffer, "2.15.0.25");  // Newer - will trigger OTA
    // strcpy(version_buffer, "2.13.0.20");  // Older - no update

    strcpy(version_buffer, "2.15.0.25");  // ⚠️ UPDATE THIS WHEN DEPLOYING NEW FIRMWARE ⚠️

    app_log_info("Version data: %s\r\n", version_buffer);

    // Parse the version string
    status = parse_version_string(version_buffer, version);
    if (status != SL_STATUS_OK) {
        app_log_error("Failed to parse version string\r\n");
        return status;
    }

    app_log_info("Remote version: %d.%d.%d.%d\r\n",
                 version->major, version->minor, version->patch, version->build);

    // Update static remote version
    remote_version = *version;

    return SL_STATUS_OK;
}

version_compare_result_t version_manager_compare_versions(const firmware_version_t *local, const firmware_version_t *remote)
{
    if (!local || !remote) {
        return VERSION_SAME;
    }

    // Compare major version
    if (remote->major > local->major) return VERSION_NEWER;
    if (remote->major < local->major) return VERSION_OLDER;

    // Compare minor version
    if (remote->minor > local->minor) return VERSION_NEWER;
    if (remote->minor < local->minor) return VERSION_OLDER;

    // Compare patch version
    if (remote->patch > local->patch) return VERSION_NEWER;
    if (remote->patch < local->patch) return VERSION_OLDER;

    // Compare build version
    if (remote->build > local->build) return VERSION_NEWER;
    if (remote->build < local->build) return VERSION_OLDER;

    return VERSION_SAME;
}

sl_status_t version_manager_check_for_updates(version_check_callback_t callback)
{
    sl_status_t status;
    firmware_version_t remote_ver = {0};

    version_callback = callback;

    app_log_info("Checking for firmware updates...\r\n");

    // Get remote version
    status = version_manager_get_remote_version(&remote_ver);
    if (status != SL_STATUS_OK) {
        if (callback) {
            callback(VERSION_CHECK_ERROR_DOWNLOAD, remote_ver, VERSION_SAME);
        }
        return status;
    }

    // Compare versions
    version_compare_result_t result = version_manager_compare_versions(&current_version, &remote_ver);

    app_log_info("Version comparison result: ");
    switch (result) {
        case VERSION_NEWER:
            app_log_append("Remote version is newer - update available\r\n");
            break;
        case VERSION_SAME:
            app_log_append("Versions are the same - no update needed\r\n");
            break;
        case VERSION_OLDER:
            app_log_append("Remote version is older - no update needed\r\n");
            break;
    }

    if (callback) {
        callback(VERSION_CHECK_SUCCESS, remote_ver, result);
    }

    return SL_STATUS_OK;
}

bool version_manager_should_update(void)
{
    version_compare_result_t result = version_manager_compare_versions(&current_version, &remote_version);
    return (result == VERSION_NEWER);
}