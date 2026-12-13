#include <math.h>

#include "jpeg_decoder.h"
#include "esp_system.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include <dirent.h> // Нужен для работы с каталогами
#include <sys/time.h>
#include <time.h>
#include <utime.h>

#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "driver/gpio.h"
#include <sys/unistd.h>
#include <sys/stat.h>
#include "driver/rtc_io.h"

// Сеть
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "lwip/sockets.h"

#define MOUNT_POINT "/sdcard"

#include "sdkconfig.h"

#include <esp_log.h>
#include <esp_system.h>
#include <sys/param.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// support IDF 5.x
#ifndef portTICK_RATE_MS
#define portTICK_RATE_MS portTICK_PERIOD_MS
#endif

#include "esp_camera.h"
#include "ota_update.h"
#include "adc.h"

#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
#include "esp_camera_af.h"
#endif


#define WIFI_SSID           "SamstillingHeimar"
#define WIFI_PASS           "HarmoniesWorlds"
#define SERVER_IP           "192.168.43.1" 
#define SERVER_PORT         8888

#define TARGET_PERIOD_SEC   600
#define MOUNT_POINT         "/sdcard"
#define FILE_PATTERN		"%s/photos/img_%04d%02d%02d_%02d%02d%02d_%05d.jpg"

#define DARK_THRESHOLD 200 
                          
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#define JUMPER_OUT_PIN  GPIO_NUM_42  // Выход (будет выдавать логический 0)
#define JUMPER_IN_PIN   GPIO_NUM_2   // Вход (будет читать уровень с подтяжкой к +3.3V)


#define CAM_PIN_PWDN -1
#define CAM_PIN_RESET -1   //software reset will be performed
#define CAM_PIN_VSYNC 6
#define CAM_PIN_HREF 7
#define CAM_PIN_PCLK 13
#define CAM_PIN_XCLK 15
#define CAM_PIN_SIOD 4
#define CAM_PIN_SIOC 5
#define CAM_PIN_D0 11
#define CAM_PIN_D1 9
#define CAM_PIN_D2 8
#define CAM_PIN_D3 10
#define CAM_PIN_D4 12
#define CAM_PIN_D5 18
#define CAM_PIN_D6 17
#define CAM_PIN_D7 16

static const char *TAG = "greenhouse_cam";
static int test_file_index = 1; // Стартовый индекс для тестовых фоток

static EventGroupHandle_t s_wifi_event_group;
RTC_DATA_ATTR static int boot_count = 0;
static int last_sent_index = 0; 
static int server_requested_index = -1;
static bool format_requested = false;
static sdmmc_card_t* global_card_handle = NULL; 

// Битовая маска системного лога ошибок (0 — все идеально)
static uint32_t hardware_errors_mask = 0; 
RTC_DATA_ATTR static int mode = 0;
RTC_DATA_ATTR static uint64_t time_to_sleep_enter = 0;
RTC_DATA_ATTR static int rtc_saved_file_index = 0; // Текущий индекс файла
static uint64_t boot_time_us = 0;
static bool ota_requested = false; // Отложенный перезапуск после обновления ПО
static bool photo_saved_this_boot = false; //Флаг того, что кадр был снят в этой сессии, а не когда либо раньше.
static uint32_t sleep_interval_sec = TARGET_PERIOD_SEC;
static bool sd_ok = false;

static char g_dir_path[64]; // Сюда автоматически запишется "/sdcard/photos"
static char g_file_ext[8];  // Сюда автоматически запишется ".jpg" (или ".raw")

// Текущий порог яркости (по умолчанию берётся из макроса DARK_THRESHOLD = 200)
static uint8_t current_dark_threshold = DARK_THRESHOLD;

// Счётчик пробуждений в RTC-памяти (увеличивается на 1 при каждом выходе из сна)
RTC_DATA_ATTR static uint32_t rtc_boot_id = 0;
static bool log_enabled = false;
static bool get_log_requested = false;

// Храним рабочую экспозицию в памяти глубокого сна (не сбрасывается между кадрами!)
RTC_DATA_ATTR static int rtc_saved_aec_value = -1;
RTC_DATA_ATTR static int rtc_saved_agc_gain  = -1;

// Структура одной строки CSV-лога за текущий сеанс
typedef struct {
    uint32_t    boot_id;
    char        timestamp[24];
    char        target_file[64];
    const char *wakeup_cause;  // Просто указатель (4 байта) вместо массива!
    int         max_luma;
    int         avg_luma;
    int         aec_gain;
    int         aec_value;
    const char *status;        // И статус тоже можно сделать указателем!
    int         vbat_mv;
} session_log_t;

// Инициализируем дефолтными значениями на старте пробуждения
static session_log_t current_log = {
    .target_file = "-",
    .wakeup_cause = "UNKNOWN",
    .max_luma = -1,
    .avg_luma = -1,
    .aec_gain = -1,
    .aec_value = -1,
    .status = "INIT",
    .vbat_mv = 0
};

#if ESP_CAMERA_SUPPORTED
static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    //XCLK 20MHz or 10MHz for OV2640 double FPS (Experimental)
    .xclk_freq_hz = 24000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    .pixel_format = PIXFORMAT_JPEG, //YUV422,GRAYSCALE,RGB565,JPEG
    .frame_size = FRAMESIZE_5MP,    //QQVGA-UXGA, For ESP32, do not use sizes above QVGA when not JPEG. The performance of the ESP32-S series has improved a lot, but JPEG mode always gives better frame rates.

    .jpeg_quality = 12, //0-63, for OV series camera sensors, lower number means higher quality
    .fb_count = 1,       //When jpeg mode is used, if fb_count more than one, the driver will work in continuous mode.
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
};

// Возвращает точное полное время бодрствования чипа в микросекундах
static inline int64_t get_total_awake_us(void) 
{
    return esp_timer_get_time() + boot_time_us;
}

// Возвращает точное полное время бодрствования в секундах
static inline uint64_t get_total_awake_sec(void) 
{
    return get_total_awake_us() / 1000000ULL;
}

void write_csv_log_to_sd(void) 
{
    if (!sd_ok || !log_enabled) return; // Если логи отключены — сразу выходим	

    const char *csv_path = MOUNT_POINT "/telemetry.csv";
    
    // Проверяем, существует ли уже файл, чтобы решить, нужно ли писать шапку
    struct stat st;
    bool need_header = (stat(csv_path, &st) != 0);

    FILE *f = fopen(csv_path, "a");
    if (!f) {
        ESP_LOGE(TAG, "[-] Не удалось открыть %s для записи лога!", csv_path);
        return;
    }

    if (need_header) {
        fprintf(f, "boot_id,timestamp,target_file,wakeup_cause,max_luma,avg_luma,aec_gain,aec_value,status,vbat_mv\n");
    }

    // Формируем актуальную временную метку на момент записи
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
	strftime(current_log.timestamp, sizeof(current_log.timestamp), "%Y-%m-%d %H:%M:%S", &timeinfo);

    // Пишем одну компактную строку в CSV
    fprintf(f, "%lu,%s,%s,%s,%d,%d,%d,%d,%s,%d\n",
            current_log.boot_id,
            current_log.timestamp,
            current_log.target_file,
            current_log.wakeup_cause,
            current_log.max_luma,
            current_log.avg_luma,
            current_log.aec_gain,
            current_log.aec_value,
            current_log.status,
            current_log.vbat_mv);

    fclose(f);
    ESP_LOGI(TAG, "[📊] Строка телеметрии записана в telemetry.csv (status=%s)", current_log.status);
}

void configure_sensor_for_timelapse(void) 
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return;

    s->set_quality(s, 5);
    s->set_gainceiling(s, GAINCEILING_4X);
    s->set_whitebal(s, 1);
    s->set_awb_gain(s, 1);
    s->set_wb_mode(s, 1); // 1 = Sunny

    if (rtc_saved_aec_value > 0 && rtc_saved_agc_gain >= 0) {
        s->set_exposure_ctrl(s, 0);
        s->set_gain_ctrl(s, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        
        s->set_aec_value(s, rtc_saved_aec_value);
        s->set_agc_gain(s, rtc_saved_agc_gain);
        ESP_LOGI(TAG, "[📸] Загружена экспозиция из RTC: aec=%d, gain=%d", 
                 rtc_saved_aec_value, rtc_saved_agc_gain);
    } else {
        // Первый старт после подачи питания: включаем автоэкспозицию для калибровки
        s->set_exposure_ctrl(s, 1);
        s->set_gain_ctrl(s, 1);
        ESP_LOGI(TAG, "[📸] Первый старт: автоэкспозиция включена.");
    }
}

static esp_err_t init_camera(void)
{
    //initialize the camera
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera Init Failed");
		hardware_errors_mask |= 0x01;
        return err;
    }

	configure_sensor_for_timelapse();
    return ESP_OK;
}

bool is_greenhouse_jumper_set(void) {
    // 1. Обязательно сбрасываем оба пина (важно для GPIO 42, так как по умолчанию он JTAG MTMS!)
    gpio_reset_pin(JUMPER_OUT_PIN);
    gpio_reset_pin(JUMPER_IN_PIN);

    // 2. Настраиваем GPIO 42 как выход и подаём на него жёсткий логический 0
    gpio_set_direction(JUMPER_OUT_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(JUMPER_OUT_PIN, 0);

    // 3. Настраиваем GPIO 2 как вход с внутренней подтяжкой к плюсу (3.3V)
    gpio_set_direction(JUMPER_IN_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(JUMPER_IN_PIN, GPIO_PULLUP_ONLY);

    // Даём 50 микросекунд на стабилизацию напряжения на дорожках
    esp_rom_delay_us(50);

    // Считываем уровень со 2-го пина
    int level = gpio_get_level(JUMPER_IN_PIN);

    // 4. ЭНЕРГОСБЕРЕЖЕНИЕ: Отключаем выход и подтяжку после опроса,
    // чтобы через перемычку не утекал ток в глубоком сне!
    gpio_set_direction(JUMPER_OUT_PIN, GPIO_MODE_DISABLE);
    gpio_set_pull_mode(JUMPER_IN_PIN, GPIO_FLOATING);

    // Если перемычка надета, ноль с GPIO 42 перетянет подтяжку GPIO 2, и level будет равен 0
    return (level == 0);
}

void init_file_system_paths(void) 
{
    char dummy_path[96];
    // Генерируем тестовый путь, чтобы вытащить структуру имени файла
    snprintf(dummy_path, sizeof(dummy_path), FILE_PATTERN, MOUNT_POINT, 2026, 1, 1, 0, 0, 0, 1);
    
    // 1. Вытаскиваем путь к папке
    char *last_slash = strrchr(dummy_path, '/');
    if (last_slash) {
        *last_slash = '\0'; // Временно обрезаем строку по последний слэш
        strcpy(g_dir_path, dummy_path);
        *last_slash = '/';  // Восстанавливаем строку
    }
    
    // 2. Вытаскиваем расширение (.jpg или .raw)
    char *last_dot = strrchr(dummy_path, '.');
    if (last_dot) {
        strcpy(g_file_ext, last_dot);
    }

    ESP_LOGW("FS_INIT", "[+] Пути успешно настроены! Папка: %s, Расширение: %s", g_dir_path, g_file_ext);
}

// --- БЛОК 2: СЕТЕВОЙ СТЭК ---
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) 
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
    }
}

bool wifi_init_sta(void) 
{
    s_wifi_event_group = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);
    wifi_config_t wifi_config = { .sta = { .ssid = WIFI_SSID, .password = WIFI_PASS } };
    esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (esp_wifi_start() != ESP_OK) return false;
    esp_wifi_set_ps(WIFI_PS_NONE);
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(8000));
    return (bits & WIFI_CONNECTED_BIT) ? true : false;
}

int create_connected_socket(void) 
{
    struct sockaddr_in dest_addr = { .sin_addr.s_addr = inet_addr(SERVER_IP), .sin_family = AF_INET, .sin_port = htons(SERVER_PORT) };
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) return -1;
    struct timeval timeout = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (connect(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) != 0) { close(sock); return -1; }
    return sock;
}

#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
static void maybe_init_autofocus(void)
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s) {
        ESP_LOGW(TAG, "AF: no sensor handle");
        return;
    }

    if (!esp_camera_af_is_supported(s)) {
        ESP_LOGI(TAG, "AF: not supported by this sensor");
        return;
    }

    esp_camera_af_config_t af_cfg = {
        .mode = ESP_CAMERA_AF_MODE_AUTO,
        .timeout_ms = CONFIG_CAMERA_AF_DEFAULT_TIMEOUT_MS,
    };

    esp_err_t ret = esp_camera_af_init(s, &af_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "AF init failed: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "AF initialized (AUTO mode)");
}
#endif
#endif

// Функция чтения 8-битного регистра камеры через шину SCCB (I2C)
uint8_t read_sensor_reg(uint16_t reg) 
{
    // Получаем указатель на внутренний SCCB-драйвер esp-camera
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return 0;
    
    // В зависимости от версии esp-camera, у сенсора есть встроенный метод чтения:
    // Если его нет, используется прямая функция из sccb.h ядра драйвера
    return s->get_reg(s, reg, 0xFF); 
}

static int write_sensor_reg(uint16_t reg, uint8_t val) 
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return -1;
    // Вызываем скрытый метод прямой записи в I2C шину датчика
    return s->set_reg(s, reg, 0xFF, val);
}

void shutdown_greenhouse_camera(void) 
{
    ESP_LOGW("main_cam", "[!] Отправляем камеру в программный PowerDown...");
    
    // Включаем бит 6 в регистре 0x3008, полностью обесточивая матрицу и объектив!
    write_sensor_reg(0x3008, 0x40); 
}

static esp_err_t init_sd_card(sdmmc_card_t** out_card) 
{
    esp_vfs_fat_sdmmc_mount_config_t mount_config = { .format_if_mount_failed = false, .max_files = 2, .allocation_unit_size = 16 * 1024 };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT; host.slot = SDMMC_HOST_SLOT_1;
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1; slot_config.clk = GPIO_NUM_39; slot_config.cmd = GPIO_NUM_38; slot_config.d0  = GPIO_NUM_40;
    return esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot_config, &mount_config, out_card);
}

uint32_t get_sd_free_mb(void) {
    if (!sd_ok) return 0; // Если карта не смонтирована (например, в mode=1), возвращаем 0
    
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(MOUNT_POINT, &total_bytes, &free_bytes) == ESP_OK) {
        return (uint32_t)(free_bytes / (1024ULL * 1024ULL)); // Переводим байты в МБ
    }
    return 0;
}


void format_sd_card(void) {
    ESP_LOGW(TAG, "Низкоуровневая очистка SD...");
    MKFS_PARM format_opt = { .fmt = FM_ANY, .au_size = 0, .align = 0, .n_fat = 2, .n_root = 512 };
    if (f_mkfs("0:", &format_opt, NULL, 1024) == FR_OK) {
        boot_count = 0; last_sent_index = 0;
    }
}

bool find_file_by_index(int index, char *out_path, size_t max_len) 
{
    DIR *dir = opendir(g_dir_path);
    if (!dir) {
        ESP_LOGE("SD_READ", "[-] Не удалось открыть каталог: %s", g_dir_path);
        return false;
    }

    // Вытаскиваем чистый формат имени файла из FILE_PATTERN (всё, что идет после папки)
    // Из "%s/photos/%04d%02d%02d_%02d%02d%02d_%05d.jpg" 
    // мы получим строку: "%04d%02d%02d_%02d%02d%02d_%05d.jpg"
    const char *pattern_filename_part = strrchr(FILE_PATTERN, '/') + 1;

    struct dirent *entry;
    bool found = false;

    while ((entry = readdir(dir)) != NULL) {
        int y, m, d, hr, min, sec, file_idx;
        
        // Пытаемся применить оригинальную маску имени файла К КАЖДОМУ файлу на флешке!
        // sscanf вернет количество успешно заполненных переменных (у нас их 7 штук)
        if (sscanf(entry->d_name, pattern_filename_part, &y, &m, &d, &hr, &min, &sec, &file_idx) == 7) {
            
            // Если маска совпала и индекс внутри файла равен искомому — файл НАЙДЕН!
            if (file_idx == index) {
                snprintf(out_path, max_len, "%s/%s", g_dir_path, entry->d_name);
                found = true;
                break;
            }
        }
    }
    closedir(dir);

    if (found) {
        ESP_LOGI("SD_READ", "[+] Файл для индекса %d успешно найден: %s", index, out_path);
    } else {
        ESP_LOGW("SD_READ", "[-] Файл с индексом %d не найден на карте памяти", index);
    }

    return found;
}

// Чтение интервала в секундах из NVS (если не задан — вернёт TARGET_PERIOD_SEC)
uint32_t load_sleep_interval_sec(void) 
{
    nvs_handle_t my_handle;
    uint32_t interval = TARGET_PERIOD_SEC; 
    if (nvs_open("storage", NVS_READONLY, &my_handle) == ESP_OK) {
        nvs_get_u32(my_handle, "sleep_sec", &interval);
        nvs_close(my_handle);
    }
    return interval;
}

// Запись нового интервала (в секундах) во флеш-память
void save_sleep_interval_sec(uint32_t new_interval) 
{
    nvs_handle_t my_handle;
    if (nvs_open("storage", NVS_READWRITE, &my_handle) == ESP_OK) {
        nvs_set_u32(my_handle, "sleep_sec", new_interval);
        nvs_commit(my_handle);
        nvs_close(my_handle);
        ESP_LOGW("NVS_CFG", "[💾] Новый интервал (%lu сек.) сохранён во флеш-память!", new_interval);
    }
}

// Читаем настройку логирования (по умолчанию true — включено)
bool load_log_enabled(void) {
    nvs_handle_t my_handle;
    uint8_t enabled = 1; 
    if (nvs_open("storage", NVS_READONLY, &my_handle) == ESP_OK) {
        nvs_get_u8(my_handle, "log_en", &enabled);
        nvs_close(my_handle);
    }
    return (enabled != 0);
}

// Сохраняем настройку во флеш-память
void save_log_enabled(bool enabled) {
    nvs_handle_t my_handle;
    if (nvs_open("storage", NVS_READWRITE, &my_handle) == ESP_OK) {
        nvs_set_u8(my_handle, "log_en", enabled ? 1 : 0);
        nvs_commit(my_handle);
        nvs_close(my_handle);
        ESP_LOGW("NVS_CFG", "[💾] Логирование в CSV %s (сохранено в NVS)", enabled ? "ВКЛЮЧЕНО" : "ОТКЛЮЧЕНО");
    }
}

// Читаем порог темноты из NVS
uint8_t load_dark_threshold(void) {
    nvs_handle_t my_handle;
    uint8_t val = DARK_THRESHOLD;
    if (nvs_open("storage", NVS_READONLY, &my_handle) == ESP_OK) {
        nvs_get_u8(my_handle, "dark_thr", &val);
        nvs_close(my_handle);
    }
    return val;
}

// Сохраняем новый порог темноты во флеш-память
void save_dark_threshold(uint8_t new_val) {
    nvs_handle_t my_handle;
    if (nvs_open("storage", NVS_READWRITE, &my_handle) == ESP_OK) {
        nvs_set_u8(my_handle, "dark_thr", new_val);
        nvs_commit(my_handle);
        nvs_close(my_handle);
        ESP_LOGW("NVS_CFG", "[💾] Новый порог темноты (%u) сохранён в NVS!", new_val);
    }
}

bool send_info() 
{
    int sock = create_connected_socket();
    if (sock < 0) return false;

    uint32_t bat_mv = read_battery_millivolts();
    uint32_t free_mb = get_sd_free_mb();

	time_t now;
	time(&now);
	
    // Пункт №3: Передаем hardware_errors_mask вместо индекса кадра в холостом пинге!
    uint32_t header[8] = { 
		hardware_errors_mask,   // [0] маска аппаратных ошибок
		0,                      // [1] зарезервировано
		bat_mv,				    // [2] напряжение батареи (или ваш текущий параметр)
		free_mb,			    // [3] свободное место на флешке
		sleep_interval_sec,      // [5] текущий интервал сна в секундах!
		rtc_saved_file_index,	// [4] всего кадров на флешке
		(uint32_t)now,			// [6] Время на плате.
		(uint32_t)current_dark_threshold // [7] текущий порог темноты (0..255)
	};
    if (send(sock, header, sizeof(header), 0) < 0) { close(sock); return false; }

	char rx_buf[128] = {0};
    // Запускаем цикл чтения сокета, пока от Flutter летят сервисные команды
    while (1) {
        memset(rx_buf, 0, sizeof(rx_buf));
        int rx_len = recv(sock, rx_buf, sizeof(rx_buf) - 1, 0);
        
        // Если сокет закрылся или произошла ошибка таймаута — выходим из цикла
        if (rx_len <= 0) {
            break; 
        }

        ESP_LOGI(TAG, "Получен сетевой пакет (%d байт): %s", rx_len, rx_buf);

        // --- 1. ЧИСТЫЙ ПАКЕТ ИНДЕКСА (ровно 4 байта без текстовых команд) ---
        if (rx_len == 4) {
            int32_t rx_index = -1; 
            memcpy(&rx_index, rx_buf, 4); 
            server_requested_index = rx_index;
            ESP_LOGW(TAG, "[🎯] Получен индекс синхронизации от смартфона: %d", server_requested_index);
            break; // Получили индекс — выходим к отправке фоток!
        }

        // Ищем указатели на все возможные команды в пакете
        char *int_ptr  = strstr(rx_buf, "INT:");
        char *time_ptr = strstr(rx_buf, "TIME:");
        char *ota_ptr  = strstr(rx_buf, "OTA:");
		char *log_ptr = strstr(rx_buf, "LOG:");
		char *dark_ptr = strstr(rx_buf, "DARK:");

        if (strstr(rx_buf, "GET_LOG") != NULL) {
            ESP_LOGW(TAG, "[📊] Запрос скачивания telemetry.csv принят!");
            get_log_requested = true;
        }

        if (dark_ptr) {
            int new_thr = -1;
            if (sscanf(dark_ptr, "DARK:%d", &new_thr) == 1 && new_thr >= 0 && new_thr <= 255) {
                current_dark_threshold = (uint8_t)new_thr;
                save_dark_threshold(current_dark_threshold);
            } else {
                ESP_LOGE("NVS_CFG", "[-] Некорректный порог яркости! Допустимо от 0 до 255.");
            }
        }
		
		if (log_ptr) {
			int state = -1;
			if (sscanf(log_ptr, "LOG:%d", &state) == 1 && (state == 0 || state == 1)) {
				log_enabled = (state == 1);
				save_log_enabled(log_enabled);
			}
		}

        // --- 2. ОБРАБОТКА КОМАНДЫ ИЗМЕНЕНИЯ ИНТЕРВАЛА СЪЕМКИ --- 
        if (int_ptr) {
            uint32_t new_sec = 0;
            if (sscanf(int_ptr, "INT:%lu", &new_sec) == 1 && new_sec >= 15 && new_sec <= 604800) {
                save_sleep_interval_sec(new_sec);
                sleep_interval_sec = new_sec;
            } else {
                ESP_LOGE("NVS_CFG", "[-] Некорректный интервал! Допустимо от 15 до 604800 сек.");
            }
        }

        // --- 3. ОБРАБОТКА КОМАНДЫ СИНХРОНИЗАЦИИ ВРЕМЕНИ + ПЕРЕИМЕНОВАНИЕ ---
        if (time_ptr) {
            uint64_t timestamp_sec = 0;
            if (sscanf(time_ptr, "TIME:%llu", &timestamp_sec) == 1) {
                int last_captured_index = rtc_saved_file_index;

                struct timeval tv = { .tv_sec = timestamp_sec, .tv_usec = 0 };
                settimeofday(&tv, NULL);
                rtc_saved_file_index = 0; 
                
                time_t now; struct tm timeinfo; time(&now); localtime_r(&now, &timeinfo);
                char time_str[64]; strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
                ESP_LOGW("RTC_SYNC", "[⏰] Ручная корректировка времени выполнена: %s", time_str);

                if (photo_saved_this_boot && last_captured_index > 0) {
                    char old_path[128];
                    if (find_file_by_index(last_captured_index, old_path, sizeof(old_path))) {
                        char new_path[128];
                        snprintf(new_path, sizeof(new_path), FILE_PATTERN, 
                                 MOUNT_POINT,
                                 (timeinfo.tm_year + 1900), (timeinfo.tm_mon + 1), timeinfo.tm_mday,
                                 timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec,
                                 last_captured_index);

                        if (rename(old_path, new_path) == 0) {
                            ESP_LOGW("RTC_SYNC", "[🎉] Свежий кадр переименован под новое время: %s", new_path);
                            photo_saved_this_boot = false;
                        }
                    }
                }
            }
        }

        // --- 4. ОБРАБОТКА КОМАНДЫ ФОРМАТИРОВАНИЯ ---
        if (strstr(rx_buf, "FORMAT_SD") != NULL) {
            ESP_LOGW(TAG, "💾 Запрос FORMAT SD-карты принят!");
            format_requested = true;
        }

        // --- 5. ЗАЩИТА ОТ СКЛЕИВАНИЯ ИНДЕКСА С ТЕКСТОВОЙ КОМАНДОЙ ---
        // Выполняется ПОСЛЕ всех текстовых команд (кроме OTA), чтобы забрать индекс с хвоста
        if (!ota_ptr && rx_len > 8 && (uint8_t)rx_buf[rx_len - 1] == 0x00) {
            memcpy(&server_requested_index, &rx_buf[rx_len - 4], 4);
            ESP_LOGW(TAG, "[🎯] Вытащен склеенный индекс синхронизации: %d", server_requested_index);
            break;
        }

        // --- 6. ОБРАБОТКА КОМАНДЫ OTA (СТРОГО В КОНЦЕ!) ---
        if (ota_ptr) {
            size_t ota_size = 0;
            if (sscanf(ota_ptr, "OTA:%d", &ota_size) == 1 && ota_size > 0) {
                struct timeval ota_timeout = { .tv_sec = 30, .tv_usec = 0 };
                setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &ota_timeout, sizeof(ota_timeout));
                
                ESP_LOGW(TAG, "🚀 Команда ОТА принята. Загрузка бинарника...");
                send(sock, "READY", 5, 0);
                vTaskDelay(pdMS_TO_TICKS(500)); 
                
                if (perform_tcp_ota(sock, ota_size)) { 
                    ESP_LOGW(TAG, "[🚀] Прошивка успешно принята! Перезапуск отложен до очистки SD.");
                    ota_requested = true;
                    close(sock);
                    break;
                }
            }
        }
    }    
    close(sock);
    return true;
}

bool send_file(uint8_t *buf, size_t len, uint32_t index, const char *full_path) 
{
    int sock = create_connected_socket();
    if (sock < 0) return false;

    // 1. Вытаскиваем чистое имя файла из пути
    const char *file_name = strrchr(full_path, '/');
    file_name = (file_name) ? (file_name + 1) : full_path;
    uint32_t name_len = strlen(file_name);

    // 2. ОТПРАВЛЯЕМ СНАЧАЛА ФИКСИРОВАННЫЙ ХЕДЕР (16 БАЙТ)
    // Передаем индекс, размер картинки и ДЛИНУ ИМЕНИ файла
    uint32_t header[4] = { index, (uint32_t)len, name_len, 0 };
    if (send(sock, header, sizeof(header), 0) < 0) { close(sock); return false; }

    // 3. ОТПРАВЛЯЕМ САМО ИМЯ ФАЙЛА (строго name_len байт, БЕЗ всяких \n)
    if (send(sock, file_name, name_len, 0) < 0) { close(sock); return false; }

    // 4. ТВОЙ РАБОЧИЙ ЦИКЛ ОТПРАВКИ ТЕЛА ФАЙЛА (JPEG)
    size_t total_sent = 0;
    while (total_sent < len) {
        size_t to_send = (len - total_sent > 4096) ? 4096 : (len - total_sent);
        int sent = send(sock, buf + total_sent, to_send, 0);
        if (sent < 0) { close(sock); return false; }
        total_sent += sent;
    }

    // Ожидание подтверждения ACK
    int32_t ack_idx = -1; 
    recv(sock, &ack_idx, sizeof(ack_idx), 0);
    close(sock);
    
    return (ack_idx == (int32_t)index) ? true : false;
}

bool is_jpeg_frame_too_dark(uint8_t *jpeg_buf, size_t jpeg_len)
{
    if (jpeg_buf == NULL || jpeg_len == 0) {
        ESP_LOGE(TAG, "Неверные входные данные буфера");
        return true; 
    }

    // 1. Настройка конфигурации для предварительного чтения заголовка
    esp_jpeg_image_cfg_t jpeg_cfg = {
        .indata = jpeg_buf,
        .indata_size = jpeg_len,
        .out_format = JPEG_IMAGE_FORMAT_RGB888, 
        .out_scale = JPEG_IMAGE_SCALE_1_8, // Декодируем в масштабе 1/8
    };

    esp_jpeg_image_output_t outimg = {0};

    // Читаем геометрию кадра из заголовка
    if (esp_jpeg_get_image_info(&jpeg_cfg, &outimg) != ESP_OK) {
        ESP_LOGE(TAG, "Не удалось получить информацию о кадре");
        return true;
    }

    // Вручную уменьшаем размеры под масштаб 1/8 и выравниваем до кратного 8
    uint32_t out_width = (outimg.width / 8 + 7) & ~7;
    uint32_t out_height = (outimg.height / 8 + 7) & ~7;
    size_t out_buf_size = out_width * out_height * 3; 

    // 2. Выделяем оперативную память под уменьшенный кадр
    uint8_t *out_img_buf = malloc(out_buf_size);
    if (out_img_buf == NULL) {
        ESP_LOGE(TAG, "Не удалось выделить RAM для кадра (%d байт)", out_buf_size);
        return true;
    }

    jpeg_cfg.outbuf = out_img_buf;
    jpeg_cfg.outbuf_size = out_buf_size;

    // 3. Запускаем декодирование
    if (esp_jpeg_decode(&jpeg_cfg, &outimg) != ESP_OK) {
        ESP_LOGE(TAG, "Ошибка декодирования JPEG кадра");
        free(out_img_buf);
        return true;
    }

    // 4. Полнокадровый расчет тестовых метрик
    uint32_t total_pixels = outimg.width * outimg.height;
    uint64_t total_brightness = 0;
    uint8_t max_brightness = 0;
    uint8_t min_brightness = 255; // Инициализируем максимумом для корректного поиска минимума

    for (uint32_t i = 0; i < total_pixels; i++) {
        uint8_t r = out_img_buf[i * 3 + 0];
        uint8_t g = out_img_buf[i * 3 + 1];
        uint8_t b = out_img_buf[i * 3 + 2];

        // Стандартный перевод RGB в яркость (Digital ITU BT.601)
        uint8_t brightness = (uint8_t)(0.299f * r + 0.587f * g + 0.114f * b);

        // Накапливаем сумму для среднего значения
        total_brightness += brightness;

        // Фиксируем максимальный пик
        if (brightness > max_brightness) {
            max_brightness = brightness;
        }

        // Фиксируем минимальное значение
        if (brightness < min_brightness) {
            min_brightness = brightness;
        }
    }

    // Сразу освобождаем буфер изображения
    free(out_img_buf);

    // Вычисляем целочисленное среднее значение с математическим округлением
    int avg_brightness = (int)((total_brightness + (total_pixels / 2)) / total_pixels);

    // 5. Вывод всех трех метрик в консоль для глубокого тестирования
    ESP_LOGI(TAG, "Тест яркости -> Минимальная: %d | Средняя: %d | Максимальная: %d", 
             min_brightness, avg_brightness, max_brightness);

	// 5.5 Лог
	current_log.max_luma = max_brightness;
	current_log.avg_luma = avg_brightness;
    
	// 6. Логическое решение по-прежнему зависит ТОЛЬКО от максимальной яркости
	if (max_brightness < current_dark_threshold) {
        ESP_LOGW(TAG, "greenhouse_cam: Наступила ночь! (Максимум %d < Порога %d)", 
                 max_brightness, DARK_THRESHOLD);
        return true; // Темно (ночь)
    }

    return false; // Светло (день)
}

camera_fb_t *take_photo(void)
{
#if defined(CONFIG_CAMERA_AF_SUPPORT) && CONFIG_CAMERA_AF_SUPPORT
    maybe_init_autofocus();
#endif
    ESP_LOGI(TAG, "Инициализация камеры...");
    if (init_camera() != ESP_OK) {
        ESP_LOGE(TAG, "[-] Сбой инициализации камеры!");
        return NULL;
    }

    sensor_t *s = esp_camera_sensor_get();

    ESP_LOGW(TAG, "[*] Запуск цикла захвата кадра...");
    int attempt = 0;
    while (get_total_awake_sec() <= (sleep_interval_sec - 5)) {
        attempt++;
        ESP_LOGI(TAG, "Taking picture (попытка %d)...", attempt);
        camera_fb_t *pic = esp_camera_fb_get();

        if (pic == NULL) {
            ESP_LOGE(TAG, "[-] Ошибка: Кадр не получен (Timeout/NO-EOI).");
            if (attempt >= 3) { // Ровно 3 попытки вместо 4!
                shutdown_greenhouse_camera();
                return NULL;
            }
        } else {
            // 1. Сразу вычисляем яркость кадра (заполняет current_log.avg_luma и max_luma)
            bool is_dark = is_jpeg_frame_too_dark(pic->buf, pic->len);

            // 2. Обновляем и плавно корректируем экспозицию для СЛЕДУЮЩЕГО сна (ДО выключения камеры!)
            if (s && current_log.avg_luma >= 0) {
                if (rtc_saved_aec_value <= 0) {
                    // Первый кадр: запоминаем реальные значения, которые подобрала автоматика после съёмки
                    rtc_saved_aec_value = s->status.aec_value;
                    rtc_saved_agc_gain  = s->status.agc_gain;
                    if (rtc_saved_agc_gain > 4) rtc_saved_agc_gain = 4;
                } else {
                    const int TARGET_MIN_LUMA = 65;   // Начинаем тянуть закат
                    const int TARGET_MAX_LUMA = 155;  // Прикрываем рассвет
                            const int MAX_SAFE_AEC  = 1100; // Потолок выдержки 
							const int MAX_SAFE_GAIN = 4;    // Жёстко держим усиление низким, чтобы не шумел JPEG

							// 1. Слишком яркое солнце (пересвет в светах): плавно прикрываем выдержку
							if (current_log.max_luma >= 253 && current_log.avg_luma > 175) {
								if (rtc_saved_agc_gain > 2) {
									rtc_saved_agc_gain--;
								} else if (rtc_saved_aec_value > 25) {
									int step = (rtc_saved_aec_value * 3) / 100;
									if (step < 2) step = 2;
									rtc_saved_aec_value -= step;
								}
							}
							// 2. Наступает закат (самые светлые участки кадра упали ниже 215): плавно тянем выдержку вверх
							else if (current_log.max_luma < 215 && current_log.avg_luma < 145) {
								if (rtc_saved_aec_value < MAX_SAFE_AEC) {
									int step = (rtc_saved_aec_value * 3) / 100;
									if (step < 2) step = 2;
									rtc_saved_aec_value += step;
									if (rtc_saved_aec_value > MAX_SAFE_AEC) rtc_saved_aec_value = MAX_SAFE_AEC;
								} else if (rtc_saved_agc_gain < MAX_SAFE_GAIN) {
									rtc_saved_agc_gain++;
								}
							}
                }
                current_log.aec_gain  = rtc_saved_agc_gain;
                current_log.aec_value = rtc_saved_aec_value;
            }

            // 3. Теперь можно обесточить камеру
            shutdown_greenhouse_camera();
            ESP_LOGW(TAG, "[SUCCESS] Кадр захвачен на попытке №%d (%zu байт), avg_luma=%d, next_aec=%d", 
                     attempt, pic->len, current_log.avg_luma, rtc_saved_aec_value);

            // 4. Если кадр слишком тёмный — сразу освобождаем буфер и возвращаем NULL
            if (is_dark) {
                ESP_LOGW(TAG, "[🌙] Кадр отброшен по порогу темноты (%d < %u).", 
                         current_log.max_luma, current_dark_threshold);
                current_log.status = "SKIP_DARK";
                esp_camera_fb_return(pic);
                return NULL;
            }

            return pic;
        }
    }
    shutdown_greenhouse_camera();
    return NULL;
}

int get_last_file_index_from_sd(void) 
{
    if (rtc_saved_file_index > 0) {
        ESP_LOGI("SD_INDEX", "[RTC-RAM] Индекс успешно взят из памяти процессора: %d", rtc_saved_file_index);
        return rtc_saved_file_index;
    }

    ESP_LOGW("SD_INDEX", "[!] RTC-RAM пуста. Сканируем папку %s на максимальный индекс...", g_dir_path);
    
    DIR *dir = opendir(g_dir_path); // Используем динамический путь!
    int max_index = 0;

    if (dir) {
        struct dirent *entry;
        char scan_pattern[16];
        // Собираем паттерн для sscanf динамически на основе расширения: "%%d%s" -> "%d.jpg"
        snprintf(scan_pattern, sizeof(scan_pattern), "%%d%s", g_file_ext);

        while ((entry = readdir(dir)) != NULL) {
            // Проверяем, что файл заканчивается на наше правильное расширение (.jpg / .raw)
            if (strstr(entry->d_name, g_file_ext) != NULL) {
                int file_idx = 0;
                // Ищем последний символ '_' в имени файла
                char *underscore = strrchr(entry->d_name, '_');
                // Считываем индекс с учетом динамического расширения
                if (underscore && sscanf(underscore + 1, scan_pattern, &file_idx) == 1) {
                    if (file_idx > max_index) {
                        max_index = file_idx;
                    }
                }
            }
        }
        closedir(dir);
    }
    
    rtc_saved_file_index = max_index;
    ESP_LOGW("SD_INDEX", "[SUCCESS] Последний индекс на флешке: %d. Сохранено в RTC!", max_index);
    return max_index;
}

bool save_photo_to_sd(camera_fb_t *fb, int index) 
{
    // Принудительно создаем папку. Если она есть, шаг просто пропустится
	mkdir(g_dir_path, 0755); 

    // 1. Получаем текущее время из встроенного RTC-счетчика ESP32-S3
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    char file_path[128];
    // 2. Собираем имя по новому паттерну: путь, дата, время, индекс
    snprintf(file_path, sizeof(file_path), FILE_PATTERN, 
             MOUNT_POINT,
             (timeinfo.tm_year + 1900), 
             (timeinfo.tm_mon + 1), 
             timeinfo.tm_mday,
             timeinfo.tm_hour, 
             timeinfo.tm_min, 
             timeinfo.tm_sec,
             index);
    
    ESP_LOGI("SD_WRITE", "Запись кадра: %s", file_path);
    FILE *f = fopen(file_path, "wb");
    if (f == NULL) {
        ESP_LOGE("SD_WRITE", "[-] Ошибка создания файла! Проверьте формат карты.");
        return false;
    }
    
    size_t written = fwrite(fb->buf, 1, fb->len, f);
    fclose(f);

    // 3. Корректируем системную дату создания/изменения файла в таблице FAT32,
    // чтобы компенсировать двойной сдвиг часового пояса (+3 часа)
    time_t raw_now;
    time(&raw_now);
    
    // Вычисляем разницу между локальным временем и UTC на плате (для MSK-3 это +10800 сек)
    struct tm utc_tm, loc_tm;
    gmtime_r(&raw_now, &utc_tm);
    localtime_r(&raw_now, &loc_tm);
    time_t tz_offset = mktime(&loc_tm) - mktime(&utc_tm);

    struct utimbuf new_times;
    new_times.actime  = raw_now - tz_offset; // Время доступа
    new_times.modtime = raw_now - tz_offset; // Время модификации (отображается в проводнике)
    
    utime(file_path, &new_times);

	// Сохраняем только имя файла без "/sdcard/photos/" (например, сдвигаем указатель)
	const char *fname = strrchr(file_path, '/');
	if (fname) {
		strcpy(current_log.target_file, fname + 1);
	}
    
    return (written == fb->len);
}

void app_main(void) 
{
    boot_time_us = (int64_t)esp_log_timestamp() * 1000LL;
    ESP_LOGW(TAG, "Begin time %lld us", boot_time_us);	

	rtc_boot_id++;
	current_log.boot_id = rtc_boot_id;

	// Устанавливаем часовой пояс UTC+3 (в формате POSIX знак инвертирован: -3 означает UTC+3)
	setenv("TZ", "MSK-3", 1);
	tzset();

    hardware_errors_mask = 0; 

    gpio_config_t o_conf = { .pin_bit_mask = (1ULL << 48), .mode = GPIO_MODE_OUTPUT, .pull_up_en = 0, .pull_down_en = 1 };
    gpio_config(&o_conf); gpio_set_level(48, 0);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK( ret );

	sleep_interval_sec = load_sleep_interval_sec();
	ESP_LOGI(TAG, "Текущий интервал просыпания: %lu сек.", sleep_interval_sec);

	log_enabled = load_log_enabled();

	current_dark_threshold = load_dark_threshold();
	ESP_LOGI(TAG, "Текущий порог темноты (max_luma): %u", current_dark_threshold);	

	init_file_system_paths(); //Файловые пути и паттерны

	uint32_t wakeup_mask = esp_sleep_get_wakeup_causes();
	
	int mode_prev = mode;
	// Mode calculating
	// mode = 0  Photo and save mode. Timer mode. This is ordinary mode. 
	// mode = 1  Photo mode. Button press mode. Photo & download. Этот mode для настройки камеры. Он делает фото и сразу отправляет его на смартфон. Turns on with a short press of the button
	// mode = 2  Hold button mode (Download mode). This mode uses for download files. Turns on with a long  press of the button
	//mode = 3  Greenhouse mode (Photo, saving and download mode). Это режим для теплицы. Кнопка игнорируется. Turns on with uncomment line below 
    if (is_greenhouse_jumper_set()) {
        mode = 3; // Greenhouse mode (Photo, saving and download mode). Кнопка игнорируется.
        ESP_LOGW(TAG, "[🌱] Перемычка GPIO 42-2 замкнута -> Включён режим ТЕПЛИЦЫ (mode = 3)");
    } 
    else if (wakeup_mask & (1 << ESP_SLEEP_WAKEUP_TIMER)) {
        mode = 0; // Timer mode (Photo and save mode)
    } 
    else if (wakeup_mask & (1 << ESP_SLEEP_WAKEUP_EXT0)) {
        if (gpio_get_level(0)) {
            mode = 1; // Button mode (Download mode)
            boot_count = 1;
        } else {
            mode = 2; // Hold button mode (Setting mode)
            while (!gpio_get_level(0)) { vTaskDelay(pdMS_TO_TICKS(100)); }
        }
    }
	ESP_LOGW(TAG, "The mode is %d", mode);
	if (mode == 3)      current_log.wakeup_cause = "MODE3_ALL";
	else if (mode == 0) current_log.wakeup_cause = "MODE0_PHOTO_SD";
	else if (mode == 1) current_log.wakeup_cause = "MODE1_PREVIEW";
	else if (mode == 2) {
		current_log.wakeup_cause = "MODE2_DOWNLOAD";
		current_log.status = "SYNC_ONLY";
		} 
	else  current_log.wakeup_cause = "POWERON";

	// 1. Снимаем плановый кадр во временный буфер
	camera_fb_t *fb = NULL;
	if (mode == 0 || mode == 1 || mode == 3) { 
		fb = take_photo(); 
	}

    // 2. Инициализируем SD-карту 
	sd_ok = false;
	if (mode==0 || mode == 2 || mode == 3) {
	    esp_err_t sd_status = init_sd_card(&global_card_handle);
		if (sd_status == ESP_OK) {
			ESP_LOGI(TAG, "Карта смонтирована!");
			sd_ok=true;
		} else {
			ESP_LOGE(TAG, "SD-card mount error: %d", sd_status);
			sd_ok = false;
		}
	    if (sd_ok) {
	        boot_count = get_last_file_index_from_sd() + 1;
			ESP_LOGI(TAG, "[+] Last file in the card %d", boot_count-1);
	        
	        // Пишем на карту, только если кадр не пустой и маска ошибок не содержит 0x02 и если кадр не слишком тёмный!!!
	        if (!(hardware_errors_mask & 0x02) && fb && fb->buf && fb->len > 0 && !is_jpeg_frame_too_dark(fb->buf, fb->len)) {
	            if (save_photo_to_sd(fb, boot_count)) {
					ESP_LOGI(TAG, "Фото записано на сд-карту");
					current_log.status = "OK";
					photo_saved_this_boot = true; // Помечаем, что этот кадр свежий (сделан сейчас)
					rtc_saved_file_index = boot_count; 
	            } else {
					ESP_LOGE(TAG, "Ошибка записи на сд-карту");
					hardware_errors_mask |= 0x04;
				}
	        }
			else {
				current_log.status = "ERR_CAM";
				ESP_LOGE(TAG, "Error hardware mask: %x", hardware_errors_mask);
				if (fb && fb->buf && fb->len > 0) {
					ESP_LOGE(TAG, "fb->buf = %p, fb->len = %d", fb->buf, fb->len);
					if (is_jpeg_frame_too_dark(fb->buf, fb->len)) {
						current_log.status = "SKIP_DARK";
						ESP_LOGE(TAG, "jpeg frame too dark!");
					}
				}
			}
	    } else {
	        hardware_errors_mask |= 0x04; 
	    }
	}

	if (mode_prev != 0) // Это может быть, если выгрузка файлов прервалась таймером
		mode = mode_prev;
    // 3. Сетевой блок (Запускается только если нажатие на кнопку(не таймер) или теплица(mode=3))
	if(mode == 1 || mode == 2 || mode == 3) {
		if (wifi_init_sta()) {
			ESP_LOGI(TAG, "Wi-Fi ОК. Передача лога ошибок: 0x%X", hardware_errors_mask);

			// Сетевой диалог А: Холостой пинг синхронизации
			send_info();

			if (server_requested_index != -1) {
				last_sent_index = server_requested_index;
			}
			// ЗАЩИТА: Если камера или флешка выдали критическую аварию, 
			// не мучаем систему отправкой очереди, а сразу завершаем сессию
						if (!(hardware_errors_mask & 0x03)) { 
				
				// === ВЕТКА 1: НАСТРОЙКА КАМЕРЫ (mode == 1) ===
				// Отправляем живой буфер fb напрямую из памяти без сохранения на SD
				if (mode == 1) {
					if (fb && fb->buf && fb->len > 0) {
						ESP_LOGI(TAG, "Режим настройки (mode=1): отправка живого кадра (%zu байт)...", fb->len);
						// Передаём временное имя файла, чтобы смартфон его корректно принял и отобразил
						if (send_file(fb->buf, fb->len, 0, "/live_preview.jpg")) {
							ESP_LOGW(TAG, "[+] Настроечный кадр успешно отправлен на смартфон!");
						} else {
							ESP_LOGE(TAG, "[-] Ошибка отправки настроечного кадра.");
						}
					} else {
						ESP_LOGE(TAG, "[-] Буфер живого кадра пуст (fb == NULL)!");
					}
					mode = 0; // Возвращаем в обычный режим перед сном
				} 
				// === ВЕТКА 2: ВЫГРУЗКА АРХИВА С SD-КАРТЫ (mode == 2 и mode == 3) ===
				else {
					bool mode_change = true;
					for (int i = last_sent_index + 1; i <= boot_count; i++) {
						if (get_total_awake_sec() >= (sleep_interval_sec - 5)) {
							ESP_LOGE(TAG, "Динамический таймер прервал очередь сессии.");
							mode_change = false;
							break;
						}

						uint8_t *file_buf = NULL; size_t file_size = 0;
						char file_path[128]; 

						if (sd_ok && !(hardware_errors_mask & 0x04)) {
							struct stat st;
							if (find_file_by_index(i, file_path, sizeof(file_path))) {
								if (stat(file_path, &st) == 0) {
									file_size = st.st_size;
									file_buf = heap_caps_malloc(file_size, MALLOC_CAP_SPIRAM);
									if (file_buf) {
										FILE *f = fopen(file_path, "rb");
										if (f) { 
											fread(file_buf, 1, file_size, f); 
											fclose(f); 
										}
									}
								}
								ESP_LOGI(TAG, "File %s upload", file_path);
							} else {
								ESP_LOGW(TAG, "File with index %d not found on SD card", i);
							}
						}

						if (file_buf && file_size > 0) {
							if (!send_file(file_buf, file_size, i, file_path)) { 
								heap_caps_free(file_buf); 
								break; 
							}
							last_sent_index = i;
							heap_caps_free(file_buf);
							vTaskDelay(pdMS_TO_TICKS(15));
						}
					}
					if (mode_change) mode = 0;
				}
			}
			
			if (get_log_requested) {
				ESP_LOGW(TAG, "Отправка логов!");

				get_log_requested = false;
				
				// Если карта ещё не примонтирована (например, в mode=1), монтируем её
				if (!sd_ok && init_sd_card(&global_card_handle) == ESP_OK) {
					sd_ok = true;
					ESP_LOGW(TAG, "Карта смонтирована");
				}

				if (sd_ok) {
					const char *csv_path = MOUNT_POINT "/telemetry.csv";
					struct stat st;
					if (stat(csv_path, &st) == 0 && st.st_size > 0) {
						uint8_t *csv_buf = heap_caps_malloc(st.st_size, MALLOC_CAP_SPIRAM);
						if (csv_buf) {
							FILE *f = fopen(csv_path, "rb");
							if (f) {
								fread(csv_buf, 1, st.st_size, f);
								fclose(f);
							}
							// Отправляем с индексом 0 (как live_preview), чтобы не сбить счётчик фото!
							if (send_file(csv_buf, st.st_size, 0, csv_path)) {
								ESP_LOGW(TAG, "[+] Файл telemetry.csv успешно отправлен на смартфон!");
							}
							heap_caps_free(csv_buf);
						}
					} else {
						ESP_LOGW(TAG, "[-] Файл telemetry.csv пуст или ещё не создан.");
					}
				}
			}

			esp_wifi_stop();
		}
	}

	//Буфер камеры больше не нужен
	if (mode == 0 || mode == 1 || mode == 3)
	{
		esp_camera_fb_return(fb); 
		esp_camera_deinit(); 		
	}	
	
	if (sd_ok && global_card_handle) {
		uint32_t bat_mv = read_battery_millivolts();
		current_log.vbat_mv = bat_mv;
		write_csv_log_to_sd(); // Пишем строку в telemetry.csv
		esp_vfs_fat_sdcard_unmount(MOUNT_POINT, global_card_handle);
	}

	if (format_requested) { 
		format_requested = false; 
		if (!sd_ok) {
			if (init_sd_card(&global_card_handle) == ESP_OK) {
				sd_ok = true;
			}
		}
		format_sd_card(); 
		rtc_saved_file_index = 0;
	} else { 
		esp_vfs_fat_sdcard_unmount(MOUNT_POINT, global_card_handle); 
	}
	
	if (ota_requested) {
		ESP_LOGW(TAG, "[🚀] Карта очищена, флаги зафиксированы. Перезапускаемся на новую прошивку!");
		vTaskDelay(pdMS_TO_TICKS(500));
		esp_restart(); // Гарантирует 100% запуск нового ПО!
	}

    // --- ФИНАЛЬНЫЙ СИНХРОННЫЙ УХОД В СОН (БЕЗ МЕТОК) ---
    gpio_hold_en(GPIO_NUM_48); 
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);

    // Включаем внутреннюю подтяжку pull-up через RTC-модуль, чтобы она работала во сне
    rtc_gpio_init(0);
    rtc_gpio_set_direction(0, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(0);
    rtc_gpio_pulldown_dis(0);

 // 850000 мкс (0.85 сек) — фиксированное время работы ROM-загрузчика и теста 8 МБ PSRAM
    // до запуска FreeRTOS + 50000 мкс на уход в сон = 900000 мкс (0.90 сек)
    const int64_t boot_overhead_us = 900000LL; 

	// Добавляем 20 мс (20000 мкс) на сам процесс остановки ядра при вызове esp_deep_sleep_start()
	int64_t total_awake_us = get_total_awake_us() + 20000LL;
	int64_t target_us      = (int64_t)sleep_interval_sec * 1000000LL;
	int64_t sleep_us       = target_us - total_awake_us;

	if (sleep_us < 1000000LL) sleep_us = 1000000LL;

    ESP_LOGW(TAG, "Бодрствовал: %.2f сек. Ухожу в глубокий сон на %.2f сек.", 
             (double)total_awake_us / 1000000.0, (double)sleep_us / 1000000.0);
             
    esp_sleep_enable_timer_wakeup((uint64_t)sleep_us);
    
    if (mode == 0 || mode == 1) {
        esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);
    }
    esp_deep_sleep_start();}
