# ColdCare IoT — firmware del nodo Edge (ESP32)

Nodo de monitoreo de la cadena de frío de medicamentos termolábiles: ESP32 DevKitC V4 + DS18B20 (interior) +
SHT31 (ambiente) + MC-38 (puerta, opcional). PlatformIO, Arduino-ESP32 3.3.12 (ESP-IDF 5.5.5,
plataforma pioarduino 55.03.312-1).
Capa Edge — responsable: **Brenda Lucía Gamio Upiachihua**.

La historia del repositorio tiene **un commit por historia de usuario** del Product Backlog; cada commit
compila para el ESP32 y pasa sus pruebas nativas.

## Estado verificado

| Verificación | Resultado |
|---|---|
| Compilación `esp32dev` y `demo` (y variante sin MC-38) | ✅ sin warnings propios · RAM 16,7 % · Flash 91,7 % (`esp32dev`, 14/11/2026, v1.2.1) |
| Pruebas nativas de `src/core/` (Unity) | ✅ 174/174 |
| Cadena completa sin hardware (nodo virtual con `src/core` → EMQX TLS → backend → acuse → API) | ✅ 11/11 contra `Backend/infra-local` |
| Contrato v1.0 validado con el esquema Pydantic del backend | ✅ (repo ColdCare1023/Backend, `contrato/`) |
| Prueba en hardware real con sensores | ⏳ pendiente; lo que falta de la v1.2.1 (H1, broker caído y AP apagado ≥ 2 h): [`docs/evidencias/H1_validacion_en_hardware_pendiente.md`](docs/evidencias/H1_validacion_en_hardware_pendiente.md) |

## Historias de usuario → módulos

| HU | Qué implementa | Módulos |
|---|---|---|
| HU-01 | DS18B20 con CRC, timeout y `SENSOR_FAULT` con motivo; `boot_id`/`seq_no`; hora solo por SNTP | `sensors/DS18B20Sensor`, `core/Sensores`, `core/Tiempo`, `system/Reloj` |
| HU-02 | SHT31 temperatura (I²C, CRC Sensirion, reintentos), falla aislada del DS18B20; tras 3 fallas de comunicación seguidas libera el bus (9 pulsos de SCL + STOP) y reinicia el sensor | `sensors/SHT31Sensor`, `core/BusI2C` |
| HU-03 | SHT31 humedad relativa, validación 0–100 %HR | `core/Sensores` |
| HU-04 | MC-38 con antirrebote 50 ms, apertura prolongada, `not_installed`; cambios de puerta guardados en LittleFS hasta su PUBACK | `sensors/MC38Sensor`, `core/Antirrebote`, `core/BitacoraPuerta`, `storage/BitacoraPuertaLittleFS` |
| HU-05 | Contrato de telemetría v1.0, `null` + `SENSOR_FAULT`, tope 768 B | `core/Payload`, `core/Registro`, `core/Json`, [`docs/contrato_payload_v1.md`](docs/contrato_payload_v1.md) |
| HU-06 | Buffer offline FIFO en LittleFS: 80 %, saturación sin sobrescribir, contador persistente, recuperación tras corte | `core/ColaLecturas`, `storage/BufferLittleFS` |
| HU-07 | Liberación **solo** con acuse lógico del backend (no con PUBACK), cuarentena, reanudación FIFO | `core/Ack`, `network/TransmisorMQTT` |
| HU-08 | Wi-Fi con backoff 1→60 s; episodio de reconexión (intentos, desde cuándo, reinicios) persistido en NVS; consola de aprovisionamiento | `network/WiFiManager`, `core/Backoff`, `core/Reconexion`, `system/DiagnosticoReconexion` |
| HU-09 | MQTT sobre TLS con CA y hostname validados, sin fallback; plazos en la unidad de cada API (H1) | `network/MQTTManager`, `core/PlazosConexion` |
| HU-13 | LWT, evento `online`, DISCONNECT ordenado con `desconexion_ordenada`, eventos de diagnóstico | `network/MQTTManager`, `system/Eventos`, `core/EstadoNodo` |
| HU-14 | Solo 8883: puerto no configurable, host sin esquema ni puerto | `config.h`, `core/Credenciales` |
| HU-21 | Firmware `demo` con excursión simulada (`simulated: true`) | `main.cpp` (`#if MODO_DEMO`) |
| HU-43 | `device_id` por NVS para alta/reemplazo | `system/Configuracion` |
| HU-44 | Rotación/revocación del token sin reiniciar | `main.cpp`, `system/Configuracion` |
| HU-48 | Evento `estado_nodo` (pendientes y su rango `pendientes_desde`/`pendientes_hasta`, pérdidas, RSSI, episodio de reconexión) | `core/EstadoNodo`, `core/ColaLecturas`, `main.cpp` |

Decisiones y desviaciones documentadas (MQTT 3.1.1 en vez de 5.0, registros binarios, cuarentena…):
[`docs/decisiones_tecnicas.md`](docs/decisiones_tecnicas.md). Las decisiones provisionales del 30/11/2026,
pendientes de ratificar con el asesor, son: retener en su segmento lo que no cabe en la cuarentena (ADR-02),
el volcado del superbloque antes de formatear (ADR-01), la redacción de la política de saturación y el conteo
del modo banco (ADR-03). El endpoint MQTT, documentado sin secretos, está en
[`docs/seguridad_produccion.md`](docs/seguridad_produccion.md).

## Uso

```bash
pio run -e esp32dev -t upload        # firmware del local
pio run -e esp32dev -t uploadfs      # CA de EMQX en data/certs/root_ca.pem (antes de instalar: borra el buffer)
pio device monitor -e esp32dev       # guarda el log con marca de tiempo (filtros time, log2file)
pio test -e native                   # pruebas (Windows sin MinGW: scripts\tests_nativos_msvc.cmd)
pio run -e demo -t upload            # SOLO para la demostración (ESP32_DEMO_01)
```

**Windows:** la primera compilación instala el toolchain de ESP-IDF con `idf_tools.py`, que aborta con
«MSys/Mingw is not supported» si existe la variable `MSYSTEM`, y Git Bash la pone siempre (aunque se haga
`env -u MSYSTEM`). Hacer ese primer `pio run` desde PowerShell, CMD o la terminal de VS Code; después
Git Bash también compila. `Backend/infra-local/scripts/flash_coldcare.sh` ya lo resuelve solo.

**Probar sin el ESP32:** `tools/nodo_core.cpp` expone `src/core` (telemetría, eventos, LWT, acuses,
desafío de posesión) como programa de línea de comandos; `Backend/infra-local/scripts/nodo_virtual.py` lo
usa para hacer de nodo contra la pila local y comprobar conexión, lecturas, acuses, duplicados, LWT y lo que
devuelve la API. Cómo compilarlo: cabecera de `tools/nodo_core.cpp`.

Binario reproducible (IOT-010): plataforma, librerías y PlatformIO están fijados por versión exacta, y
con `SOURCE_DATE_EPOCH` el mismo commit produce el mismo `firmware.bin`. CI publica el binario y su
SHA-256 como artefacto; para verificar uno localmente:

```bash
SOURCE_DATE_EPOCH=$(git log -1 --format=%ct) pio run -e esp32dev && shasum -a 256 .pio/build/esp32dev/firmware.bin
```

Aprovisionamiento por consola serie (sin secretos en el repositorio; los valores nunca se imprimen):

```
nvs set wifi_ssid <red>
nvs set wifi_pass <clave>
nvs set mqtt_host <xxxxxxxx.ala.us-east-1.emqxsl.com>
nvs set mqtt_token <token del dispositivo>
nvs set device_id ESP32_FARMACIA_01
nvs set clave_servicio <clave de servicio de este nodo, 12+ caracteres>
reiniciar
```

IOT-002: con credenciales y clave de servicio, tras el reinicio la consola solo acepta `estado`, `rssi`
y `ayuda`. Para mantenimiento: `desbloquear <clave_servicio>` (10 minutos; `bloquear` la cierra antes).
Cinco claves erróneas seguidas imponen 10 minutos de espera. La clave se guarda solo como huella
SHA-256, y cada cambio (`config_modificada`), desbloqueo y reinicio manual se publica como evento.
Sin clave de servicio el nodo avisa en el arranque de que la consola sigue abierta.

IOT-006 (opcional, broker con TLS mutuo): `tls csr` genera en el nodo una clave EC P-256 (nunca se
muestra) e imprime la CSR con `CN=<device_id>`; firmada por la CA de dispositivos
(`Backend/infra-local/scripts/firmar_csr_nodo.sh` en el entorno local), se instala con
`tls certificado <base64>` y se aplica al reiniciar. `tls borrar` elimina clave y certificado.

Otros comandos: `estado`, `rssi` (protocolo C-5), `ayuda`.

## Pines (ESP32 DevKitC V4)

| Señal | GPIO | Nota |
|---|---|---|
| DS18B20 DQ | 4 | pull-up externo 4,7 kΩ a 3V3, 3 hilos |
| SHT31 SDA / SCL | 21 / 22 | dirección 0x44 |
| MC-38 | 27 | pull-up interno, contacto a GND |
| Botón demo | 0 (BOOT) | solo firmware `demo` |

## Build flags por nodo

| Flag | Defecto | Uso |
|---|---|---|
| `DEVICE_ID` | `ESP32_FARMACIA_01` | Identidad (NVS `device_id` la reemplaza) |
| `MC38_INSTALADO` | `1` | `0` sin sensor de puerta (entorno `sin_mc38`, compilado en el CI) |
| `TLS_ESPERA_HORA_TOPE_MS` | `300000` | HU-09: tope de espera de SNTP antes de avisar y reintentarlo (mínimo 60000; menos no compila); sin hora el nodo no conecta |
| `BUFFER_MAX_SEGMENTOS` | `300` | Reducir solo para pruebas de saturación |
| `BUFFER_RETENER_SIN_ESPACIO` | `1` | HU-07 esc. 1 (ADR-02). *Decisión provisional, pendiente de ratificar con el asesor*: sin sitio en la cuarentena, el registro se retiene en su segmento en vez de borrarse; `0` vuelve a descartarlo con evidencia en NVS |
| `BUFFER_FORMATEAR_SI_NO_MONTA` | `1` | HU-06 esc. 2. *Decisión provisional, pendiente de ratificar con el asesor*: formatear si LittleFS no monta, después de guardar en NVS la evidencia y un volcado del superbloque (comando `volcado`); `0` no formatea |
| `BUFFER_MAX_RESCATE_CRUDO` | `768` | HU-06 esc. 2. *Decisión provisional, pendiente de ratificar con el asesor*: antes de formatear se rescatan en crudo los registros válidos más recientes (CRC32) y vuelven a la cola; `0` sin rescate |
| `LOG_NIVEL_INFO` | `1` | `0` silencia `LOG_I` (`[CAP]` y `[BOOT]` se mantienen) |
