/*
 * USB -> SoftAP para ESP32-S3 N16R8
 *
 * PC con internet por Ethernet comparte por USB (ICS en Windows /
 * Compartir Internet en Mac). La ESP se presenta como tarjeta de red
 * USB RNDIS (o CDC-NCM si se desactiva ECM_RNDIS), pide IP por DHCP,
 * crea un SoftAP WiFi con clave y hace NAT/NAPT para que el telefono
 * navegue.
 *
 * Uso exclusivo en redes y equipos propios o con autorizacion.
 *
 * El glue del netif USB sigue el patron oficial de Espressif
 * esp-iot-bridge (components/iot_bridge/src/bridge_usb.c, Apache-2.0),
 * adaptado: aqui el USB es la WAN con DHCP cliente (en esp-iot-bridge
 * el USB es lado cliente con DHCP servidor) y el SoftAP es la LAN.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "dhcpserver/dhcpserver.h"
#include "web_portal.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
#include "tusb.h"
#include "class/net/net_device.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#endif

#if __has_include("config_ricardo.h")
#include "config_ricardo.h"
#else
#include "config_ricardo_ejemplo.h"
#endif

#define USB_TX_TIMEOUT_MS 100

/*
 * Campo de clave de longitud fija (64 bytes).
 * volatile obliga a leerlo de flash en tiempo de ejecucion (util si se
 * distribuye un binario precompilado con un marcador reemplazable).
 * Al compilar desde fuente con tu config_ricardo.h, tu clave va aqui
 * directamente y el marcador no aparece en el binario.
 */
static const volatile char s_clave_campo[64] = AP_CLAVE;

static const char *TAG = "usb_softap";
static esp_netif_t *s_usb_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_ap_iniciado = false;

/* ---------- Netif USB (WAN): glue lwIP <-> TinyUSB (RNDIS / NCM) ---------- */

static esp_err_t usb_recv_callback(void *buffer, uint16_t len, void *ctx)
{
    (void)ctx;
    if (s_usb_netif) {
        esp_netif_receive(s_usb_netif, buffer, len, NULL);
    }
    return ESP_OK;
}

#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
/* esp_tinyusb solo compila tinyusb_net.c en modo NCM; en ECM_RNDIS
   (Windows) implementamos aqui los callbacks que pide TinyUSB. */
#define USB_TX_POOL_SIZE  8
#define USB_TX_FRAME_MAX  1514

uint8_t tud_network_mac_address[6] = {0x02, 0, 0, 0, 0, 1};

typedef struct {
    uint16_t len;
    uint8_t data[USB_TX_FRAME_MAX];
} usb_tx_pkt_t;

static usb_tx_pkt_t s_tx_pool[USB_TX_POOL_SIZE];
static QueueHandle_t s_tx_free_queue = NULL;
static QueueHandle_t s_tx_queue = NULL;

static void usb_tx_task(void *arg)
{
    (void)arg;
    uint8_t idx = 0;
    for (;;) {
        if (xQueueReceive(s_tx_queue, &idx, portMAX_DELAY) == pdTRUE) {
            usb_tx_pkt_t *pkt = &s_tx_pool[idx];
            TickType_t start = xTaskGetTickCount();
            const TickType_t timeout = pdMS_TO_TICKS(USB_TX_TIMEOUT_MS);
            bool can_send = false;

            while (tud_mounted()) {
                if (tud_network_can_xmit(pkt->len)) {
                    can_send = true;
                    break;
                }
                if ((xTaskGetTickCount() - start) >= timeout) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(1));
            }
            if (can_send) {
                tud_network_xmit(pkt->data, pkt->len);
            }
            xQueueSend(s_tx_free_queue, &idx, 0);
        }
    }
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    usb_recv_callback((void *)src, size, NULL);
    tud_network_recv_renew();
    return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    memcpy(dst, ref, arg);
    return arg;
}

void tud_network_init_cb(void) {}

/* esp_tinyusb no incluye ECM_RNDIS en su descriptor por defecto:
   anunciamos la interfaz RNDIS nosotros para que Windows la vea. */
static const uint8_t s_rndis_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + TUD_RNDIS_DESC_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_RNDIS_DESCRIPTOR(0, 0, 0x81, 8, 0x02, 0x82, 64),
};
#endif

/* IDF 5.5: input_fn devuelve void salvo CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS. */
#if CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
static esp_err_t usb_input(void *h, void *buffer, size_t len, void *l2_buff)
#else
static void usb_input(void *h, void *buffer, size_t len, void *l2_buff)
#endif
{
    struct netif *netif = h;
    struct pbuf *p;

    if (!buffer || !netif_is_up(netif)) {
#if CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
        return ESP_FAIL;
#else
        return;
#endif
    }
    /* CONFIG_LWIP_L2_TO_L3_COPY=y: copiamos, el buffer es de TinyUSB */
    p = pbuf_alloc(PBUF_RAW, len, PBUF_RAM);
    if (p == NULL) {
#if CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
        return ESP_ERR_NO_MEM;
#else
        return;
#endif
    }
    memcpy(p->payload, buffer, len);
    (void)l2_buff;
    if (netif->input(p, netif) != ERR_OK) {
        pbuf_free(p);
#if CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
        return ESP_FAIL;
#else
        return;
#endif
    }
#if CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
    return ESP_OK;
#endif
}

static err_t usb_low_level_output(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    esp_netif_t *esp_netif = esp_netif_get_handle_from_netif_impl(netif);
    esp_err_t ret;

    if (!esp_netif) {
        return ERR_IF;
    }
    if (p->next == NULL) {
        ret = esp_netif_transmit(esp_netif, p->payload, p->len);
    } else {
        struct pbuf *q = pbuf_alloc(PBUF_RAW_TX, p->tot_len, PBUF_RAM);
        if (q == NULL) {
            return ERR_MEM;
        }
        pbuf_copy(q, p);
        ret = esp_netif_transmit(esp_netif, q->payload, q->tot_len);
        pbuf_free(q);
    }
    return (ret == ESP_OK) ? ERR_OK : ERR_IF;
}

static err_t usb_netif_init(struct netif *netif)
{
    netif->name[0] = 'u';
    netif->name[1] = 's';
    netif->output = etharp_output;
    netif->linkoutput = usb_low_level_output;
    netif->hwaddr_len = ETHARP_HWADDR_LEN;
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

static esp_err_t usb_io_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
    if (!s_tx_free_queue || !s_tx_queue || !tud_mounted() || len > USB_TX_FRAME_MAX) {
        return ESP_FAIL;
    }
    uint8_t idx = 0;
    if (xQueueReceive(s_tx_free_queue, &idx, pdMS_TO_TICKS(USB_TX_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_tx_pool[idx].len = (uint16_t)len;
    memcpy(s_tx_pool[idx].data, buffer, len);
    if (xQueueSend(s_tx_queue, &idx, pdMS_TO_TICKS(USB_TX_TIMEOUT_MS)) != pdTRUE) {
        xQueueSend(s_tx_free_queue, &idx, 0);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
#else
    return tinyusb_net_send_sync(buffer, (uint16_t)len, NULL, pdMS_TO_TICKS(USB_TX_TIMEOUT_MS));
#endif
}

static esp_err_t usb_io_transmit_wrap(void *h, void *buffer, size_t len, void *netstack_buf)
{
    (void)netstack_buf;
    return usb_io_transmit(h, buffer, len);
}

static void usb_driver_free_rx_buffer(void *h, void *buffer)
{
    (void)h;
    (void)buffer; /* eb siempre NULL: el buffer lo maneja TinyUSB */
}

static esp_netif_driver_ifconfig_t s_usb_driver_ifconfig = {
    .handle = "USB",
    .transmit = usb_io_transmit,
    .transmit_wrap = usb_io_transmit_wrap,
    .driver_free_rx_buffer = usb_driver_free_rx_buffer,
};

static const struct esp_netif_netstack_config s_usb_netstack_config = {
    .lwip = {
        .init_fn = usb_netif_init,
        .input_fn = usb_input,
    },
};

static void tinyusb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!s_usb_netif) {
        return;
    }
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        ESP_LOGI(TAG, "USB conectado a la PC, pidiendo IP por DHCP");
        esp_netif_action_connected(s_usb_netif, NULL, 0, NULL);
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        ESP_LOGW(TAG, "USB desconectado");
        esp_netif_action_disconnected(s_usb_netif, NULL, 0, NULL);
    }
}

static void usb_wan_init(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    mac[0] = (mac[0] | 0x02) & ~0x01; /* local, unicast */

    const esp_netif_inherent_config_t base_cfg = {
        .flags = ESP_NETIF_DHCP_CLIENT | ESP_NETIF_FLAG_GARP |
                 ESP_NETIF_FLAG_EVENT_IP_MODIFIED,
        .get_ip_event = IP_EVENT_ETH_GOT_IP,
        .lost_ip_event = IP_EVENT_ETH_LOST_IP,
        .if_key = "USB_WAN",
        .if_desc = "usb-wan",
        .route_prio = 100,
    };
    esp_netif_config_t cfg = {
        .base = &base_cfg,
        .driver = &s_usb_driver_ifconfig,
        .stack = &s_usb_netstack_config,
    };
    s_usb_netif = esp_netif_new(&cfg);
    ESP_ERROR_CHECK(s_usb_netif ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_netif_set_mac(s_usb_netif, mac));
    esp_netif_action_start(s_usb_netif, NULL, 0, NULL);

    /* MAC del lado PC: la misma con el ultimo bit cambiado (par Ethernet) */
    tinyusb_net_config_t net_config = {
        .on_recv_callback = usb_recv_callback,
    };
    memcpy(net_config.mac_addr, mac, sizeof(mac));
    net_config.mac_addr[5] ^= 0x01;
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
    memcpy(tud_network_mac_address, net_config.mac_addr, 6);
    s_tx_free_queue = xQueueCreate(USB_TX_POOL_SIZE, sizeof(uint8_t));
    s_tx_queue = xQueueCreate(USB_TX_POOL_SIZE, sizeof(uint8_t));
    ESP_ERROR_CHECK((s_tx_free_queue && s_tx_queue) ? ESP_OK : ESP_ERR_NO_MEM);
    for (uint8_t i = 0; i < USB_TX_POOL_SIZE; i++) {
        ESP_ERROR_CHECK(xQueueSend(s_tx_free_queue, &i, 0) == pdTRUE ? ESP_OK : ESP_FAIL);
    }
    BaseType_t ok = xTaskCreate(usb_tx_task, "usb_tx", 4096, NULL, 5, NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
#else
    ESP_ERROR_CHECK(tinyusb_net_init(&net_config));
#endif

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(tinyusb_event_cb);
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
    tusb_cfg.descriptor.full_speed_config = s_rndis_config_desc;
#endif
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    /* Arranca el cliente DHCP; si la PC aun no comparte, reintenta solo */
    esp_netif_action_connected(s_usb_netif, NULL, 0, NULL);
}

/* ---------- SoftAP (LAN) + NAPT ---------- */

static void ap_set_dns(const char *dns_ip)
{
    esp_netif_dns_info_t dns = {0};
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(dns_ip);
    dns.ip.type = IPADDR_TYPE_V4;
    ESP_ERROR_CHECK(esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns));
}

static void wifi_ap_init(void)
{
    /* Validar clave antes de iniciar DHCP o WiFi.
       Comparacion caracter por caracter para no crear una segunda copia
       del marcador en el binario. */
    size_t clave_len = 0;
    while (clave_len < sizeof(s_clave_campo) && s_clave_campo[clave_len] != '\0') {
        clave_len++;
    }
    /* Cualquier marcador de ejemplo empieza con "__": no arrancar con el. */
    bool sin_parchear = clave_len >= 2 &&
        s_clave_campo[0] == '_' && s_clave_campo[1] == '_';
    if (sin_parchear || clave_len < 8 || clave_len >= sizeof(s_clave_campo)) {
        /* Nunca arrancar abierto ni con la clave-marcador conocida:
           sin SSID visible se nota al instante que falta poner la clave. */
        ESP_LOGE(TAG, "Sin clave valida: crea main/config_ricardo.h con tu "
                      "clave (8-63 caracteres) y vuelve a flashear. SoftAP NO arranca.");
        return;
    }

    size_t ssid_len = strlen(AP_SSID);
    if (ssid_len == 0 || ssid_len > 32) {
        ESP_LOGE(TAG, "AP_SSID invalido (debe tener entre 1 y 32 caracteres). SoftAP NO arranca.");
        return;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(s_ap_netif ? ESP_OK : ESP_FAIL);

    /* IP propia del SoftAP, distinta de casa e ICS */
    esp_netif_ip_info_t ip_info = {0};
    ip_info.ip.addr = esp_ip4addr_aton(AP_IP);
    ip_info.gw.addr = esp_ip4addr_aton(AP_IP);
    ip_info.netmask.addr = esp_ip4addr_aton(AP_NETMASK);
    ESP_ERROR_CHECK(esp_netif_dhcps_stop(s_ap_netif));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap_netif, &ip_info));

    dhcps_offer_t offer_dns = OFFER_DNS;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                           ESP_NETIF_DOMAIN_NAME_SERVER,
                                           &offer_dns, sizeof(offer_dns)));
    ap_set_dns(DNS_RESPALDO);
    ESP_ERROR_CHECK(esp_netif_dhcps_start(s_ap_netif));

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    wifi_config_t wifi_cfg = {
        .ap = {
            .ssid_len = (uint8_t)ssid_len,
            .channel = AP_CANAL,
            .max_connection = AP_MAX_CLIENTES,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {.capable = true, .required = false},
        },
    };
    memcpy(wifi_cfg.ap.ssid, AP_SSID, ssid_len);
    memcpy(wifi_cfg.ap.password, (const void *)s_clave_campo, clave_len);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* NAT: los clientes del SoftAP salen por la interfaz por defecto (USB) */
    ESP_ERROR_CHECK(esp_netif_napt_enable(s_ap_netif));
    s_ap_iniciado = true;
    ESP_LOGI(TAG, "SoftAP \"%s\" en %s, NAPT activo", AP_SSID, AP_IP);
}

/* ---------- Eventos IP del USB ---------- */

static void ip_event_handler(void *arg, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    if (event_id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "USB con IP: " IPSTR "  puerta: " IPSTR,
                 IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.gw));
        esp_netif_set_default_netif(s_usb_netif);

        if (!s_ap_iniciado) {
            ESP_LOGW(TAG, "USB listo, pero SoftAP no arranco (revisa tu config_ricardo.h)");
            return;
        }

        /* Pasa el DNS que dio la PC a los clientes del SoftAP */
        esp_netif_dns_info_t dns = {0};
        if (esp_netif_get_dns_info(s_usb_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
            dns.ip.u_addr.ip4.addr != 0) {
            ESP_ERROR_CHECK(esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns));
            ESP_LOGI(TAG, "DNS para el telefono: " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        }
        ESP_LOGI(TAG, "Listo: conecta el telefono a \"%s\"", AP_SSID);
    } else if (event_id == IP_EVENT_ETH_LOST_IP) {
        ESP_LOGW(TAG, "USB perdio la IP. Revisa que la PC siga compartiendo internet");
        if (s_ap_iniciado) {
            ap_set_dns(DNS_RESPALDO);
        }
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                               ip_event_handler, NULL));

    wifi_ap_init();
    if (s_ap_iniciado) {
        ESP_ERROR_CHECK(web_portal_start());
    }
    usb_wan_init();
    ESP_LOGI(TAG, "Esperando IP por USB (activa ICS/Compartir en la PC)");
}
