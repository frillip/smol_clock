#include "nvs_cache.h"

#include <nvs.h>
#include <nvs_flash.h>

static bool ready;

void nvs_cache_init(Stream *output)
{
    esp_err_t err = nvs_flash_init_partition(NVS_CACHE_PARTITION);

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        // Only a cache: start it afresh.
        output->printf("NVS cache: unusable (%s), erased\n", esp_err_to_name(err));
        if (nvs_flash_erase_partition(NVS_CACHE_PARTITION) == ESP_OK)
        {
            err = nvs_flash_init_partition(NVS_CACHE_PARTITION);
        }
    }
    ready = err == ESP_OK;
    if (err == ESP_ERR_NOT_FOUND)
    {
        output->printf("NVS cache: no cache partition (the ESP needs flashing once over USB "
                       "for the new partition table)\n");
    }
    else if (!ready)
    {
        output->printf("NVS cache: %s\n", esp_err_to_name(err));
    }
}


bool nvs_cache_ready(void)
{
    return ready;
}


static void print_partition(Stream *output, const char *label)
{
    nvs_stats_t stats;
    esp_err_t err = nvs_get_stats(label, &stats);

    if (err != ESP_OK)
    {
        output->printf("%s %s", label, err == ESP_ERR_NOT_FOUND ? "none" : esp_err_to_name(err));
        return;
    }
    output->printf("%s %u of %u entries used (%u %%), %u namespace%s", label,
                   (unsigned)stats.used_entries, (unsigned)stats.total_entries,
                   stats.total_entries != 0U
                       ? (unsigned)(stats.used_entries * 100U / stats.total_entries)
                       : 0U,
                   (unsigned)stats.namespace_count, stats.namespace_count == 1U ? "" : "s");
}


void nvs_print_usage(Stream *output)
{
    output->printf("NVS:      ");
    print_partition(output, NVS_DEFAULT_PART_NAME);
    output->printf("; ");
    if (ready)
    {
        print_partition(output, NVS_CACHE_PARTITION);
    }
    else
    {
        output->printf("%s not in use", NVS_CACHE_PARTITION);
    }
    output->printf("\n");
}
