// Commands for WiFi and setup, the same for every way to the network.
#include <string.h>

#include "pet_priv.h"

PET_HANDLER(cmd_open_setup)
{
    pet_net_request_setup();
    return ESP_OK;
}

PET_HANDLER(cmd_wifi_list)
{
    pet_net_list(cJSON_AddArrayToObject(result, "networks"));
    return ESP_OK;
}

PET_HANDLER(cmd_wifi_scan) { return pet_net_scan(cJSON_AddArrayToObject(result, "networks")); }

PET_HANDLER(cmd_wifi_add)
{
    const char *ssid = pet_str_arg(args, "ssid"), *pass = pet_str_arg(args, "password");
    const cJSON *prio = cJSON_GetObjectItemCaseSensitive(args, "priority");
    if (!ssid[0] || strlen(ssid) > 32 || (pass && strlen(pass) > 63)) return ESP_ERR_INVALID_ARG;
    return pet_net_add(ssid, pass ? pass : "", prio ? prio->valueint : 10);
}

PET_HANDLER(cmd_wifi_forget) { return pet_net_forget(pet_str_arg(args, "ssid")); }

static const pet_arg_t ADD_ARGS[] = {
    {"ssid", PET_STRING, "Network name", true},
    {"password", PET_STRING, "Password (omit for an open network)", false},
    {"priority", PET_INT, "0-255, higher is tried first", false},
};
static const pet_arg_t FORGET_ARGS[] = {{"ssid", PET_STRING, "Network to remove (omit for all)", false}};

const pet_command_t pet_net_commands[PET_NET_COMMANDS] = {
    PET_CMD("open-setup", "Open the setup access point for 10 minutes", cmd_open_setup),
    PET_CMD("wifi-list", "List saved networks", cmd_wifi_list),
    PET_CMD("wifi-scan", "Search for networks", cmd_wifi_scan),
    PET_CMD("wifi-add", "Save a network", cmd_wifi_add, PET_ARGS(ADD_ARGS)),
    PET_CMD("wifi-forget", "Remove saved networks", cmd_wifi_forget, PET_ARGS(FORGET_ARGS)),
};
