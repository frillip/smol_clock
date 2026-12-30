#ifndef ESP_NETIF_H_STUB
#define ESP_NETIF_H_STUB
typedef struct
{
    int unused;
} esp_netif_t;
typedef struct
{
    int unused;
} esp_ip6_addr_t;
typedef int esp_err_t;
#define ESP_OK   0
#define ESP_FAIL (-1)
esp_netif_t *esp_netif_get_default_netif(void);
esp_err_t esp_netif_get_ip6_global(esp_netif_t *netif, esp_ip6_addr_t *address);
#endif
