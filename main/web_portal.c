#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "nvs.h"
#include "web_portal.h"

#define PROFILE_NAMESPACE "usb_softap"
#define PROFILE_KEY "host_profile"
#define PROFILE_POST_MAX 32

typedef enum {
    HOST_PROFILE_WINDOWS = 0,
    HOST_PROFILE_MAC_LINUX = 1,
} host_profile_t;

static const char *TAG = "web_portal";
static httpd_handle_t s_server;

static const char PAGE_HEADER[] =
    "<!doctype html><html lang=\"es\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>USB SoftAP - Configuracion</title><style>"
    "body{font-family:system-ui,sans-serif;background:#f3f5f8;color:#172033;"
    "margin:0;padding:24px;line-height:1.5}.wrap{max-width:680px;margin:auto}"
    ".card{background:white;border-radius:16px;padding:20px;margin:16px 0;"
    "box-shadow:0 2px 12px #17203312}h1{font-size:1.5rem;margin:0 0 8px}"
    "h2{font-size:1.1rem}.muted{color:#5d687b}.choice{display:block;width:100%;"
    "padding:13px;margin:10px 0;border:1px solid #cbd3df;border-radius:10px;"
    "background:white;color:#172033;font-size:1rem;text-align:left}"
    ".notice{padding:12px;border-radius:10px;background:#fff3cd}"
    "ol{padding-left:22px}a{color:#075dcc}</style></head><body><main class=\"wrap\">"
    "<h1>Configuracion del USB SoftAP</h1>"
    "<p class=\"muted\">Elige el tipo de computadora conectada al USB para ver la guia.</p>";

static const char PAGE_CHOICES[] =
    "<section class=\"card\"><h2>Perfil de computadora</h2>"
    "<form method=\"post\" action=\"/profile\">"
    "<button class=\"choice\" name=\"profile\" value=\"windows\">Windows</button>"
    "<button class=\"choice\" name=\"profile\" value=\"mac_linux\">Mac o Linux</button>"
    "</form>";

static const char PAGE_WINDOWS[] =
    "<p><strong>Perfil guardado: Windows</strong></p>"
    "<p>Este firmware usa USB RNDIS para Windows.</p>"
    "<ol><li>Conecta la placa al PC con un cable USB de datos.</li>"
    "<li>En Windows abre <code>ncpa.cpl</code>. En las propiedades de la "
    "conexion Ethernet, abre <strong>Uso compartido</strong>, activa "
    "Compartir Internet y selecciona el adaptador de la ESP32.</li>"
    "<li>Conecta el telefono al Wi-Fi de la ESP32.</li></ol>"
    "<p>Windows guarda esta autorizacion en el PC; la placa no puede activarla "
    "por ti.</p>";

static const char PAGE_MAC_LINUX[] =
    "<p><strong>Perfil guardado: Mac o Linux</strong></p>"
    "<p class=\"notice\">Este perfil guarda tu seleccion y muestra esta guia; "
    "no cambia el tipo USB del firmware. La version actual esta configurada "
    "para RNDIS y aun no esta verificada en Mac o Linux.</p>"
    "<h2>Mac</h2><p>Para usar la placa, el firmware tendra que admitir un "
    "modo USB compatible (por ejemplo ECM o NCM). Despues, activa "
    "<strong>Compartir Internet</strong> en Ajustes del Sistema y comparte "
    "Ethernet hacia la interfaz de red USB.</p>"
    "<h2>Linux</h2><p>Se necesitara el modo USB compatible y una interfaz de "
    "red reconocida por Linux. En NetworkManager, configura la conexion "
    "Ethernet USB para compartir con otros equipos.</p>"
    "<p>La pagina no cambia ajustes ni permisos del Mac o PC.</p>";

static const char PAGE_FOOTER[] =
    "</section><section class=\"card\"><p class=\"muted\">La seleccion se "
    "guarda en la placa y se conserva al reiniciarla. Para abrir esta pagina "
    "desde el telefono, conectate al Wi-Fi de la ESP32 y visita "
    "<code>http://192.168.50.1</code>.</p></section>"
    "</main></body></html>";

static esp_err_t load_profile(host_profile_t *profile)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(PROFILE_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *profile = HOST_PROFILE_WINDOWS;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    uint8_t stored_profile = HOST_PROFILE_WINDOWS;
    err = nvs_get_u8(handle, PROFILE_KEY, &stored_profile);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *profile = HOST_PROFILE_WINDOWS;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (stored_profile > HOST_PROFILE_MAC_LINUX) {
        ESP_LOGW(TAG, "Perfil guardado desconocido; se muestra Windows");
        *profile = HOST_PROFILE_WINDOWS;
        return ESP_OK;
    }

    *profile = (host_profile_t)stored_profile;
    return ESP_OK;
}

static esp_err_t save_profile(host_profile_t profile)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(PROFILE_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, PROFILE_KEY, (uint8_t)profile);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t send_chunk(httpd_req_t *req, const char *chunk)
{
    return httpd_resp_sendstr_chunk(req, chunk);
}

static esp_err_t profile_get_handler(httpd_req_t *req)
{
    host_profile_t profile;
    esp_err_t err = load_profile(&profile);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No se pudo leer el perfil guardado: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "No se pudo leer la configuracion");
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    err = send_chunk(req, PAGE_HEADER);
    if (err == ESP_OK) {
        err = send_chunk(req, PAGE_CHOICES);
    }
    if (err == ESP_OK) {
        err = send_chunk(req, profile == HOST_PROFILE_WINDOWS ? PAGE_WINDOWS : PAGE_MAC_LINUX);
    }
    if (err == ESP_OK) {
        err = send_chunk(req, PAGE_FOOTER);
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, NULL);
    }
    return err;
}

static esp_err_t profile_post_handler(httpd_req_t *req)
{
    char body[PROFILE_POST_MAX];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Solicitud invalida");
    }

    size_t received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No se recibio el perfil");
        }
        received += (size_t)ret;
    }
    body[received] = '\0';

    host_profile_t profile;
    if (strcmp(body, "profile=windows") == 0) {
        profile = HOST_PROFILE_WINDOWS;
    } else if (strcmp(body, "profile=mac_linux") == 0) {
        profile = HOST_PROFILE_MAC_LINUX;
    } else {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Perfil desconocido");
    }

    esp_err_t err = save_profile(profile);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No se pudo guardar el perfil: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "No se pudo guardar el perfil");
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_sendstr(req, "");
}

esp_err_t web_portal_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = profile_get_handler,
    };
    const httpd_uri_t profile_uri = {
        .uri = "/profile",
        .method = HTTP_POST,
        .handler = profile_post_handler,
    };

    err = httpd_register_uri_handler(s_server, &root_uri);
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(s_server, &profile_uri);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No se pudo registrar la pagina de configuracion: %s",
                 esp_err_to_name(err));
        httpd_stop(s_server);
        s_server = NULL;
        return err;
    }

    ESP_LOGI(TAG, "Pagina de perfiles disponible en http://192.168.50.1");
    return ESP_OK;
}
