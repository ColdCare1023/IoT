#ifndef CONFIG_H
#define CONFIG_H

/**
 * ThermoTrace Edge — configuración del nodo ESP32 DevKitC V4.
 *
 * Todo lo que un técnico puede necesitar cambiar por nodo se sobreescribe con
 * `build_flags` en platformio.ini (o, en tiempo de ejecución, por NVS desde la
 * consola serie). NINGUNA credencial vive en este archivo (RNF-05).
 */

// =========================================================================
// Identidad y versión
// =========================================================================
#ifndef DEVICE_ID
  #define DEVICE_ID "ESP32_FARMACIA_01"   // único por nodo; NVS "device_id" lo reemplaza
#endif
#define FW_MAYOR  1
#define FW_MENOR  2
#define FW_PARCHE 3

// =========================================================================
// Credenciales — vacías a propósito (RNF-05). Precedencia: NVS > build_flags.
// =========================================================================
#ifndef WIFI_SSID
  #define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
  #define WIFI_PASSWORD ""
#endif
#ifndef MQTT_HOST
  #define MQTT_HOST ""                    // p. ej. xxxxxxxx.ala.us-east-1.emqxsl.com
#endif
#ifndef MQTT_TOKEN
  #define MQTT_TOKEN ""
#endif
#define NVS_NAMESPACE "thermotrace"

// =========================================================================
// Pines (ver 02-hardware-circuito/OE2.I2_circuito_y_BOM.md)
// =========================================================================
#define PIN_DS18B20   4    // 1-Wire, pull-up EXTERNO 4,7 kΩ a 3V3, alimentación de 3 hilos
#define PIN_I2C_SDA   21   // SHT31
#define PIN_I2C_SCL   22   // SHT31
#define SHT31_DIRECCION 0x44
#define PIN_MC38      27   // reed switch a GND, pull-up INTERNO (no es pin de strapping)
#define PIN_BOTON_DEMO 0   // botón BOOT de la placa; solo se usa en el entorno `demo`

// ¿Hay MC-38 instalado en este nodo? Sin él, door_open = null (HU-04 esc. 4).
#ifndef MC38_INSTALADO
  #define MC38_INSTALADO 1
#endif


// Modo demo (entorno `demo`): permite inyectar excursiones SIMULADAS marcadas
// con "simulated": true. Jamás compilar en el firmware del local real.
#ifndef MODO_DEMO
  #define MODO_DEMO 0
#endif

// Comandos de banco (solo entorno `esp32dev`): `buffer llenar <n>` escribe
// registros SINTÉTICOS ("simulated": true) para el ensayo de saturación del
// ADR-18. `produccion` y `demo` lo anulan con -UCOMANDOS_BANCO.
#ifndef COMANDOS_BANCO
  #define COMANDOS_BANCO 0
#endif
#if COMANDOS_BANCO && defined(EXIGIR_CA_EMBEBIDA) && EXIGIR_CA_EMBEBIDA
  #error "COMANDOS_BANCO no puede compilarse en el firmware de produccion"
#endif

// =========================================================================
// Muestreo
// =========================================================================
// Perfil de captura aprobado el 14/11/2026 (HU-01 esc. 1).
// Se puede cambiar por NVS ("intervalo_s", 10..3600) sin recompilar.
#define INTERVALO_MUESTREO_S_DEFECTO 10
#define INTERVALO_MUESTREO_S_MIN     10
#define INTERVALO_MUESTREO_S_MAX     3600

// 750 ms es la conversión máxima a 12 bits según hoja de datos.
#define DS18B20_TIMEOUT_CONVERSION_MS 1000
#define SHT31_REINTENTOS              3
#define SHT31_TIMEOUT_I2C_MS          50
// HU-02: tras estas mediciones seguidas sin comunicación (sin ACK, timeout o
// CRC en T y HR) se libera el bus I²C (9 pulsos de SCL + STOP) y se reinicia
// el SHT31 (core/BusI2C.h). Con el intervalo inicial de 10 s, un intento cada 30 s.
#define SHT31_FALLAS_ANTES_DE_RECUPERAR 3
#define MC38_POLL_MS                  50
#define MC38_DEBOUNCE_MS              50

// =========================================================================
// MQTT / EMQX Cloud Serverless — solo TLS en 8883, sin fallback a 1883
// =========================================================================
// HU-14: el puerto NO es configurable. Definirlo por build flag es un error
// de compilación, no una advertencia: no existe forma de apuntar a 1883.
#if defined(MQTT_PORT)
  #error "MQTT_PORT no es configurable: solo se admite mqtts (TLS) en 8883 (HU-14)."
#endif
#define MQTT_PORT                 8883
#define MQTT_QOS                  1
#define MQTT_KEEPALIVE_S          60
#define MQTT_COMMAND_TIMEOUT_MS   5000   // espera de CONNACK / PUBACK / SUBACK
#define TLS_HANDSHAKE_TIMEOUT_MS  10000
// Peor espera de lwIP al resolver un host cuyo DNS no responde (H1 del banco):
// 7 s por servidor (1 + 1 + 2 + 3 s, DNS_MAX_RETRIES = 4) × 3 servidores
// (CONFIG_LWIP_DNS_MAX_SERVERS). Derivación en core/PlazosConexion.h.
// El plazo de la conexión TCP es core::PLAZO_CLIENTE_TLS_MS (10 s), aplicado con
// setConnectionTimeout(): sin él, el cliente TLS usa 30 s por defecto.
#define DNS_PEOR_BLOQUEO_MS       21000
#define ACK_LOGICO_TIMEOUT_MS     8000   // espera del acuse del backend tras el PUBACK
#define CERT_CA_ARCHIVO           "/certs/root_ca.pem"
// HU-09 esc. 2: sin hora SNTP no se puede comprobar la vigencia del certificado
// del broker y el CONNECT (que lleva el token) NO sale. Tras este tope sin hora
// el nodo lo registra en el log y fuerza otra consulta SNTP, y lo repite cada
// tope; sigue SIN conectar (no hay excepción) y las lecturas, en LittleFS.
// Mínimo 60 s (core::ESPERA_HORA_TOPE_MINIMO_MS): un valor menor no compila.
#ifndef TLS_ESPERA_HORA_TOPE_MS
  #define TLS_ESPERA_HORA_TOPE_MS   300000UL
#endif
// Buffer de lectura y de escritura de lwmqtt (cada uno). Un PUBLISH entero
// (cabecera + tópico + carga) debe caber: el `estado_nodo` de peor caso, con
// device_id de 50 caracteres, ocupa ~1,2 KB desde la v1.2.1
// (test_estado_nodo_peor_caso_cabe_en_backend_y_en_mqtt). Antes 1024.
#define MQTT_BUFFER_BYTES         1536
// IOT-004: plazo para que una imagen instalada por OTA demuestre que funciona
// (captura una lectura y conecta con el broker) antes de revertirla.
#define OTA_PLAZO_VERIFICACION_MS (15UL * 60UL * 1000UL)

// Tópicos: farmacias/<device_id>/{lecturas|eventos|ack}
#define TOPICO_PREFIJO "farmacias/"

// HU-13 esc. 2: antes de un DISCONNECT voluntario (rotación de token, prueba
// del relevo, reversión OTA) el nodo publica `desconexion_ordenada` con el
// motivo. El backend debe admitir ese `event_type` en contrato_v1.EventoV1;
// mientras no lo haga lo descarta con un aviso en su log, sin otro efecto.
// -DPUBLICAR_DESCONEXION_ORDENADA=0 lo apaga.
#ifndef PUBLICAR_DESCONEXION_ORDENADA
  #define PUBLICAR_DESCONEXION_ORDENADA 1
#endif

// =========================================================================
// Buffer offline (LittleFS, partición "littlefs" de 1472 KB; 1408 KB en producción)
// =========================================================================
#define LITTLEFS_ETIQUETA_PARTICION "littlefs"
#ifndef BUFFER_REGISTROS_POR_SEGMENTO
  #define BUFFER_REGISTROS_POR_SEGMENTO 100   // 4000 B ≈ 1 bloque
#endif
#ifndef BUFFER_MAX_SEGMENTOS
  #define BUFFER_MAX_SEGMENTOS 300            // 30 000 lecturas ≈ 83 h a 10 s (reducir solo en pruebas)
#endif
#define BUFFER_UMBRAL_AVISO_PCT       80
#define BUFFER_UMBRAL_REARME_PCT      70
#define BUFFER_MAX_CUARENTENA         250
// HU-07 esc. 1: pasadas las 250 nominales, el desborde de la cuarentena no
// tiene tope de entradas: usa el espacio físico que sobra en LittleFS tras la
// reserva y los bloques que la cola necesita para su capacidad nominal (ver
// core::ColaLecturas::cuarentenarCabeza y partitions.csv).
#define BUFFER_RESERVA_BYTES          (16 * 1024)
// HU-07 esc. 1 / ADR-02. DECISIÓN PROVISIONAL, pendiente de ratificar con el
// asesor: 1 = sin sitio en la cuarentena ni en su desborde, el registro se
// RETIENE en su segmento (/tt/retenidos.bin) en vez de borrarse; la FIFO sigue
// y el segmento cede su sitio solo si una lectura nueva lo necesita (entonces
// se cuenta como descartado en NVS). 0 = política previa: descartar con
// evidencia en NVS.
#ifndef BUFFER_RETENER_SIN_ESPACIO
  #define BUFFER_RETENER_SIN_ESPACIO 1
#endif
#define BUFFER_MAX_SEGMENTOS_RETENIDOS 30   // <= core::MAX_SEGMENTOS_RETENIDOS (32)
// HU-06 esc. 2: reintentos del montaje de LittleFS antes de considerarlo
// fallido; la evidencia va a NVS antes de formatear.
#define BUFFER_INTENTOS_MONTAJE       3
#define BUFFER_ESPERA_MONTAJE_MS      250
// HU-06 esc. 2. DECISIÓN PROVISIONAL, pendiente de ratificar con el asesor:
// 1 = si no monta tras los reintentos se formatea la partición ENTERA
// (continuidad del monitoreo); ANTES se guarda en NVS la evidencia y un volcado
// acotado de los bloques 0 y 1 (superbloque de LittleFS, 512 B leídos con
// esp_partition_read, que descifra en `produccion`), exportable con el comando
// `volcado`. Lo que hubiera en la cola se pierde igual: el volcado conserva la
// evidencia del fallo; los registros válidos se RESCATAN en crudo antes de
// formatear (ver BUFFER_MAX_RESCATE_CRUDO) y vuelven a la cola. 0 = no se
// formatea (el nodo opera sin buffer y cuenta cada lectura como perdida; el
// volcado también se guarda).
// Los reintentos ayudan ante un fallo transitorio, rara vez ante un
// superbloque dañado (fallo determinista).
#ifndef BUFFER_FORMATEAR_SI_NO_MONTA
  #define BUFFER_FORMATEAR_SI_NO_MONTA 1
#endif
// HU-06 esc. 2. DECISIÓN PROVISIONAL, pendiente de ratificar con el asesor:
// antes de formatear se recorre la partición en crudo (esp_partition_read) y
// se conservan en RAM los N registros válidos más recientes (CRC32 correcto,
// sin repetir boot_id/seq_no); tras formatear vuelven a la cola en orden FIFO.
// Solo se descarta lo que falla el CRC (contado en el evento `arranque`). N está
// acotado por RAM (40 B c/u, al arrancar, antes de WiFi/TLS): 768 ≈ 2 h a 10 s.
// Lo que no cabe queda contado (`fs_rescate_fuera_de_tope`). 0 = sin rescate.
#ifndef BUFFER_MAX_RESCATE_CRUDO
  #define BUFFER_MAX_RESCATE_CRUDO 768
#endif
#define DRENAJE_MAX_POR_CICLO         20

// Pausa entre intentos de drenaje cuando el backend no acusa (backoff propio,
// para no republicar en ráfaga si FastAPI o PostgreSQL están caídos).
#define DRENAJE_REINTENTO_BASE_MS     5000
#define DRENAJE_REINTENTO_MAX_MS      60000

// =========================================================================
// Wi-Fi — backoff exponencial (HU-08)
// =========================================================================
#define WIFI_BACKOFF_BASE_MS      1000
#define WIFI_BACKOFF_MAX_MS       60000
#define WIFI_BACKOFF_FACTOR       2
#define WIFI_TIMEOUT_ASOCIACION_MS 15000
#define WIFI_UMBRAL_DIAGNOSTICO_INTENTOS 5
// HU-08 esc. 3: el episodio de reconexión (intentos, desde cuándo, reinicios)
// se guarda en NVS al abrirlo, al cruzar el umbral y al cerrarlo; entre medias,
// como mucho una vez por este intervalo de uptime (core/Reconexion.h).
#define RECONEXION_INTERVALO_PERSISTENCIA_S 60

// =========================================================================
// Tiempo y diagnóstico
// =========================================================================
#define NTP_SERVIDOR_1 "pool.ntp.org"
#define NTP_SERVIDOR_2 "time.google.com"
#define NTP_SERVIDOR_3 "time.cloudflare.com"
#define NTP_TIMEOUT_MS 10000
#define INTERVALO_ESTADO_MS   300000   // evento "estado_nodo" cada 5 min (HU-48, C-5)
#define CAPACIDAD_EVENTOS_RAM 24
// HU-04: cambios de puerta guardados en LittleFS hasta su PUBACK (/tt/puerta.bin,
// 16 + 20 B por evento + 4 B de CRC: 200 caben en un bloque de 4 KB).
#define CAPACIDAD_EVENTOS_PUERTA 200

// =========================================================================
// Registro por serie. `LOG_I` se puede silenciar; la línea [CAP] de cada
// captura se imprime SIEMPRE: la usan los scripts de QA (ensayo doméstico).
// =========================================================================
#ifndef LOG_NIVEL_INFO
  #define LOG_NIVEL_INFO 1
#endif
#if LOG_NIVEL_INFO
  #define LOG_I(tag, fmt, ...) Serial.printf("[%s] " fmt "\n", tag, ##__VA_ARGS__)
#else
  #define LOG_I(tag, fmt, ...) ((void)0)
#endif
#define LOG_E(tag, fmt, ...) Serial.printf("[%s] ERROR: " fmt "\n", tag, ##__VA_ARGS__)

#endif  // CONFIG_H
