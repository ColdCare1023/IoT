/**
 * ThermoTrace Edge — firmware del nodo IoT (ESP32 DevKitC V4)
 * ============================================================
 * Tesis: Sistema IoT con IA y trazabilidad digital verificable para el
 * monitoreo de la cadena de frío de medicamentos termolábiles (Lima).
 * Capa Edge — responsable: Brenda Lucía Gamio Upiachihua.
 *
 * Dos tareas FreeRTOS en el núcleo 1 (el 0 queda para la pila Wi-Fi):
 *
 *   Captura (prioridad 3) — cada intervalo: DS18B20 + SHT31 + MC-38 →
 *       registro binario → LittleFS. SIEMPRE se guarda primero (offline-first):
 *       la captura nunca espera a la red.
 *   Red     (prioridad 2) — Wi-Fi con backoff exponencial, SNTP, canal
 *       MQTT/TLS hacia EMQX Cloud (solo 8883, CA validada), eventos de
 *       conectividad y diagnóstico (online, LWT, arranque, buffer), drenaje
 *       FIFO del buffer con acuse lógico y consola serie.
 *
 * Flujo de una lectura:
 *   sensores → RegistroLectura (CRC32) → LittleFS
 *            → JSON v1.0 → PUBLISH QoS 1 → PUBACK (broker)
 *            → acuse lógico del backend tras COMMIT en PostgreSQL
 *            → recién ahí se libera de LittleFS.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_flash_encrypt.h>
#include <esp_secure_boot.h>
#include <esp_system.h>
#include <esp_timer.h>

#include "config.h"
#include "core/Backoff.h"
#include "core/Consola.h"
#include "core/Credenciales.h"
#include "core/EstadoNodo.h"
#include "core/Json.h"
#include "core/LlenadoBanco.h"
#include "core/Payload.h"
#include "core/Pem.h"
#include "core/Posesion.h"
#include "core/Reconexion.h"
#include "core/Registro.h"
#include "core/Tiempo.h"
#include "core/TiempoGuardado.h"
#include "network/MQTTManager.h"
#include "network/TransmisorMQTT.h"
#include "network/WiFiManager.h"
#include "sensors/DS18B20Sensor.h"
#include "sensors/MC38Sensor.h"
#include "sensors/SHT31Sensor.h"
#include "storage/BitacoraPuertaLittleFS.h"
#include "storage/BufferLittleFS.h"
#include "system/ActualizacionOTA.h"
#include "system/CertificadoCliente.h"
#include "system/Configuracion.h"
#include "system/DiagnosticoReconexion.h"
#include "system/Eventos.h"
#include "system/Reloj.h"
#include "system/Watchdog.h"

// =========================================================================
// Estado global
// =========================================================================
static ConfiguracionNodo g_config;
static uint32_t g_bootId = 0;
static uint32_t g_seqNo = 0;  // solo lo escribe la tarea de captura

static DS18B20Sensor ds18b20(PIN_DS18B20);
static SHT31Sensor sht31(SHT31_DIRECCION, PIN_I2C_SDA, PIN_I2C_SCL);
#if MC38_INSTALADO
static MC38Sensor mc38(PIN_MC38);
#endif
static BufferLittleFS buffer;
static BitacoraPuertaLittleFS bitacoraPuerta;  // HU-04: cambios de puerta hasta su PUBACK
static WiFiClientSecure tls;
static WiFiManager wifi;
static MQTTManager mqtt(tls);

static volatile bool g_revisarTokenYa = false;

// IOT-002: consola de escritura bloqueada en un nodo aprovisionado con clave
// de servicio. La consola se atiende solo en la tarea de red.
static core::EstadoConsola g_consola;
static core::FrenoIntentos g_frenoConsola;
static String g_huellaServicio;
static bool g_aprovisionadoAlArrancar = false;

static void publicarEventoDirecto(const char* tipo, const std::string& detalle);

// IOT-004: autodiagnóstico de una imagen recién instalada por OTA.
static bool g_imagenAPrueba = false;
static volatile bool g_capturoLectura = false;
// BUF-01: captura → guardado en LittleFS. Solo la escribe la tarea de captura.
static core::TiempoGuardado g_tiempoGuardado;
static bool g_conectoBroker = false;
// HU-44 (A-1): la conexión en curso usa el token de relevo (aún no vigente en NVS).
static bool g_relevoEnPrueba = false;
// HU-44: el broker rechazó el relevo en este ciclo (la consola aún no cambió).
static bool g_relevoRechazado = false;

#if MODO_DEMO
// Excursión SIMULADA para la demo/sustentación. Cada lectura afectada lleva
// "simulated": true. Este código no existe en el firmware de producción.
static volatile uint32_t g_demoRestantes = 0;
static volatile int16_t g_demoTempCenti = 1250;  // 12,50 °C
#endif

// =========================================================================
// Utilidades
// =========================================================================
static const char* nombreReinicio(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXTERNAL";
        case ESP_RST_SW:        return "SOFTWARE";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "OTHER_WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

static const char* textoGuardado(core::ResultadoGuardado g) {
    switch (g) {
        case core::ResultadoGuardado::Guardado:             return "OK";
        case core::ResultadoGuardado::SaturadoNoAlmacenado: return "SATURADO";
        default:                                            return "ERROR_ESCRITURA";
    }
}

static void textoCentesimas(char* buf, size_t n, int32_t c, bool nulo) {
    if (nulo) {
        snprintf(buf, n, "NULL");
        return;
    }
    const int32_t a = c < 0 ? -c : c;
    snprintf(buf, n, "%s%ld.%02ld", c < 0 ? "-" : "", (long)(a / 100), (long)(a % 100));
}

// =========================================================================
// Captura
// =========================================================================
static core::RegistroLectura capturar() {
    core::RegistroLectura r;
    r.bootId = g_bootId;
    r.seqNo = ++g_seqNo;
    r.uptimeS = uptimeSegundos();
    const uint32_t epoch = epochAhora();  // 0 si no hay SNTP: no se inventa la hora
    if (epoch != 0) {
        r.capturadoEpoch = epoch;
        r.poner(core::BANDERA_TIEMPO_SNTP, true);
    }

    // Nunca un código de error como valor: una falla sale como
    // SENSOR_FAULT con su motivo (HU-01 esc. 2 y 3).
    core::fijarDS18B20(r, ds18b20.leer());
    alimentarWatchdog();
    core::fijarSHT31(r, sht31.leer());  // independiente del DS18B20

    // HU-04: sin MC-38 (esc. 4) la puerta queda vacía: door_open = null y
    // mc38_status = "not_installed" (core::fijarPuerta, pruebas nativas).
    core::LecturaPuerta puerta;
#if MC38_INSTALADO
    puerta.huboApertura = mc38.huboApertura();
    puerta.abiertaEnVentanaS = mc38.segundosAbiertaEnVentana();
    // HU-35: la apertura en curso viaja desde el primer segundo, no solo
    // pasado un umbral. `door_open_s` solo cuenta dentro de la ventana de
    // muestreo y nunca supera el intervalo, así que no sirve para decir
    // cuánto lleva abierta la puerta. El umbral del aviso lo aplica el
    // backend (PUERTA_UMBRAL_PROLONGADA_SEGUNDOS).
    puerta.rachaS = mc38.rachaSegundos();
    mc38.cerrarVentana();
#endif
    core::fijarPuerta(r, MC38_INSTALADO != 0, puerta);

    r.fwMayor = FW_MAYOR;
    r.fwMenor = FW_MENOR;
    r.fwParche = FW_PARCHE;

#if MODO_DEMO
    if (g_demoRestantes > 0) {
        g_demoRestantes = g_demoRestantes - 1;
        r.tempDsCenti = g_demoTempCenti;
        r.falloDs = core::FalloSensor::Ninguno;
        r.poner(core::BANDERA_SIMULADO, true);
    }
#endif
    return r;
}

/// Línea fija por captura. La consumen los scripts de QA (ensayo doméstico
/// de 2–3 h): no cambiar el formato sin actualizar analizar_ensayo.py.
static void imprimirCaptura(const core::RegistroLectura& r, core::ResultadoGuardado g) {
    char ds[16], sht[16], hr[16];
    textoCentesimas(ds, sizeof(ds), r.tempDsCenti, r.falloDs != core::FalloSensor::Ninguno);
    textoCentesimas(sht, sizeof(sht), r.tempShtCenti, r.falloShtT != core::FalloSensor::Ninguno);
    textoCentesimas(hr, sizeof(hr), r.humShtCenti, r.falloShtH != core::FalloSensor::Ninguno);
    const char* dsF = core::codigoFallo(r.falloDs);
    const char* shF = core::codigoFallo(r.falloShtT != core::FalloSensor::Ninguno ? r.falloShtT : r.falloShtH);
    const char* puerta = r.tiene(core::BANDERA_MC38_INSTALADO)
                             ? (r.tiene(core::BANDERA_PUERTA_ABIERTA) ? "1" : "0")
                             : "NA";
    const std::string t = r.tiene(core::BANDERA_TIEMPO_SNTP) ? core::formatearISO8601(r.capturadoEpoch)
                                                             : std::string("-");
    Serial.printf("[CAP] boot=%lu seq=%lu up=%lu t=%s tq=%s ds=%s ds_f=%s sht=%s hr=%s sht_f=%s "
                  "door=%s door_s=%u sim=%d g=%s q=%lu ocup=%u heap=%lu tg_ms=%lu\n",
                  (unsigned long)r.bootId, (unsigned long)r.seqNo, (unsigned long)r.uptimeS, t.c_str(),
                  r.tiene(core::BANDERA_TIEMPO_SNTP) ? "sntp" : "nosync", ds, dsF ? dsF : "-", sht,
                  hr, shF ? shF : "-", puerta, (unsigned)r.puertaAbiertaS,
                  r.tiene(core::BANDERA_SIMULADO) ? 1 : 0, textoGuardado(g),
                  (unsigned long)buffer.pendientes(), (unsigned)buffer.ocupacionPct(),
                  (unsigned long)ESP.getFreeHeap(), (unsigned long)g_tiempoGuardado.ultimoMs);
}

#if MODO_DEMO
static void revisarBotonDemo() {
    static uint32_t presionadoDesde = 0;
    static bool disparado = false;
    const bool presionado = digitalRead(PIN_BOTON_DEMO) == LOW;
    if (!presionado) {
        presionadoDesde = 0;
        disparado = false;
        return;
    }
    if (presionadoDesde == 0) presionadoDesde = millis();
    if (!disparado && millis() - presionadoDesde > 1000) {  // pulsación larga: evita toques accidentales
        disparado = true;
        g_demoTempCenti = 1250;
        g_demoRestantes = 4;
        LOG_I("DEMO", "Excursion SIMULADA: 12.50 C en las proximas 4 lecturas (simulated=true).");
    }
}
#endif

// HU-44: última captura, para la muestra `lectura_vigente` que publica el
// núcleo de red mientras el backend retiene la telemetría.
static portMUX_TYPE g_muxUltima = portMUX_INITIALIZER_UNLOCKED;
static core::RegistroLectura g_ultimaCaptura;
static bool g_hayUltimaCaptura = false;

static bool leerUltimaCaptura(core::RegistroLectura& r) {
    portENTER_CRITICAL(&g_muxUltima);
    const bool hay = g_hayUltimaCaptura;
    if (hay) r = g_ultimaCaptura;
    portEXIT_CRITICAL(&g_muxUltima);
    return hay;
}

#if COMANDOS_BANCO
// ADR-18: registros sintéticos pendientes de `buffer llenar <n>`. Los escribe
// la tarea de captura (única dueña de g_seqNo), por tandas, entre capturas.
// La consola no toca el contador: deja sus órdenes en el buzón.
static core::BuzonLlenadoBanco g_bancoOrdenes;
static uint32_t g_bancoPorLlenar = 0;  // solo la tarea de captura
static constexpr uint32_t BANCO_TANDA = 20;  // por paso de 50 ms

static void llenarBufferBanco() {
    if (g_bancoOrdenes.aplicar(g_bancoPorLlenar) == core::OrdenBanco::Cancelar) {
        // Lo imprime esta tarea: confirma que la cancelación se aplicó.
        Serial.printf("[BANCO] llenado cancelado: pendientes=%lu/%lu ultimo_seq=%lu\n",
                      (unsigned long)buffer.pendientes(), (unsigned long)buffer.capacidad(),
                      (unsigned long)g_seqNo);
        return;
    }
    if (g_bancoPorLlenar == 0) return;
    core::RegistroLectura plantilla;
    if (!leerUltimaCaptura(plantilla)) return;
    const uint32_t tanda =
        core::tandaLlenadoBanco(g_bancoPorLlenar, buffer.pendientes(), buffer.capacidad(), BANCO_TANDA);
    // La tanda entera se escribe con una operación de LittleFS por segmento,
    // no una por registro: a ~7 registros/s el llenado de 30 000 tardaba una hora.
    core::RegistroLectura lote[BANCO_TANDA];
    const uint32_t uptime = uptimeSegundos();
    const uint32_t epoch = epochAhora();
    for (uint32_t i = 0; i < tanda; ++i) lote[i] = core::registroSintetico(plantilla, g_seqNo + 1 + i, uptime, epoch);
    size_t guardados = 0;
    // H12: un sintético que no cabe no es una lectura perdida; no cuenta en
    // perdidas_total ni consume seq_no (lo usa la próxima captura real).
    const core::ResultadoGuardado resultado =
        buffer.guardarLote(lote, tanda, guardados, core::ContarPerdidas::No);
    const uint32_t seqAnterior = g_seqNo;
    const bool falla = resultado != core::ResultadoGuardado::Guardado;
    g_seqNo = core::ultimoSeqBanco(seqAnterior, (uint32_t)guardados);
    for (size_t i = 0; i < guardados; ++i) {
        --g_bancoPorLlenar;
        if ((seqAnterior + i + 1) % 1000 == 0) {
            Serial.printf("[BANCO] pendientes=%lu/%lu faltan=%lu\n", (unsigned long)buffer.pendientes(),
                          (unsigned long)buffer.capacidad(), (unsigned long)g_bancoPorLlenar);
        }
    }
    if (falla) {
        LOG_E("Banco", "Sintetico seq=%lu no cupo (%s): llenado detenido; no cuenta como perdida.",
              (unsigned long)(g_seqNo + 1), textoGuardado(resultado));
        g_bancoPorLlenar = 0;
        return;
    }
    if (tanda == 0 || g_bancoPorLlenar == 0) {
        Serial.printf("[BANCO] llenado terminado: pendientes=%lu/%lu ultimo_seq=%lu\n",
                      (unsigned long)buffer.pendientes(), (unsigned long)buffer.capacidad(),
                      (unsigned long)g_seqNo);
        g_bancoPorLlenar = 0;
    }
}

// ADR-18: progreso del vaciado, para medir cuánto tarda sin consultar la base.
// Solo lo usa la tarea de red; cuenta desde el arranque.
static uint32_t g_bancoDrenados = 0;

static void reportarDrenajeBanco(int confirmados) {
    if (confirmados <= 0) return;
    const uint32_t antes = g_bancoDrenados;
    g_bancoDrenados += (uint32_t)confirmados;
    if (g_bancoDrenados / 1000 != antes / 1000) {
        Serial.printf("[BANCO] drenados=%lu pendientes=%lu/%lu\n", (unsigned long)g_bancoDrenados,
                      (unsigned long)buffer.pendientes(), (unsigned long)buffer.capacidad());
    }
}
#endif

#if MC38_INSTALADO
/// HU-04: el cambio se guarda en LittleFS antes de publicarse; sobrevive a un
/// reinicio y a una desconexión larga (core/BitacoraPuerta.h). Sin LittleFS,
/// la cola en RAM de siempre.
static void anotarCambioPuerta(bool abierta) {
    if (bitacoraPuerta.disponible()) {
        switch (bitacoraPuerta.anotar(abierta, g_bootId, uptimeSegundos(), epochAhora())) {
            case core::ResultadoAnotacion::Guardado:
                return;
            case core::ResultadoAnotacion::Descartado:
                LOG_E("Puerta", "Bitacora llena (%u eventos sin publicar): cambio descartado y contado "
                                "(total %lu).", (unsigned)CAPACIDAD_EVENTOS_PUERTA,
                      (unsigned long)bitacoraPuerta.descartados());
                return;
            case core::ResultadoAnotacion::SinPersistir:
                LOG_E("Puerta", "No se pudo escribir la bitacora: el cambio queda en RAM hasta publicarse.");
                return;
        }
    }
    core::ObjetoJSON d;
    d.booleano("door_open", abierta);
    encolarEvento("puerta", d.cerrar());
}
#endif

static void taskCaptura(void*) {
    suscribirTareaAlWatchdog("Captura");
    TickType_t ultimo = xTaskGetTickCount();
    const TickType_t paso = pdMS_TO_TICKS(MC38_POLL_MS);

    for (;;) {
        const int64_t inicioUs = esp_timer_get_time();  // BUF-01: antes de leer los sensores
        const core::RegistroLectura r = capturar();
        portENTER_CRITICAL(&g_muxUltima);
        g_ultimaCaptura = r;
        g_hayUltimaCaptura = true;
        portEXIT_CRITICAL(&g_muxUltima);
        const core::ResultadoGuardado g = buffer.guardar(r);
        // guardar() vuelve con el archivo cerrado: la lectura ya está confirmada en flash.
        g_tiempoGuardado.registrar((uint32_t)((esp_timer_get_time() - inicioUs) / 1000),
                                   g == core::ResultadoGuardado::Guardado);
        if (g == core::ResultadoGuardado::Guardado) g_capturoLectura = true;  // IOT-004
        if (g != core::ResultadoGuardado::Guardado) {
            LOG_E("Captura", "Lectura seq=%lu NO almacenada (%s): contada como perdida.",
                  (unsigned long)r.seqNo, textoGuardado(g));
        }
        imprimirCaptura(r, g);

        // Espera hasta el próximo ciclo muestreando la puerta cada 50 ms.
        const TickType_t intervalo = pdMS_TO_TICKS(g_config.intervaloMuestreoS * 1000UL);
        for (;;) {
            const int32_t faltan = (int32_t)(ultimo + intervalo - xTaskGetTickCount());
            if (faltan <= (int32_t)paso) break;
            vTaskDelay(paso);
#if MC38_INSTALADO
            // HU-04 esc. 1: cada cambio estable de la puerta queda registrado
            // con su propio timestamp (evento "puerta"), además del resumen
            // por ventana que viaja en la telemetría.
            if (mc38.poll()) anotarCambioPuerta(mc38.abierta());
#endif
#if MODO_DEMO
            revisarBotonDemo();
#endif
#if COMANDOS_BANCO
            llenarBufferBanco();
#endif
            alimentarWatchdog();
        }
        vTaskDelayUntil(&ultimo, intervalo);
    }
}

// =========================================================================
// Consola serie (aprovisionamiento sin recompilar y sin secretos en el repo)
// =========================================================================
static void imprimirEstado() {
    const core::EstadoPerdidas p = buffer.perdidas();
    Serial.printf("\n== ThermoTrace Edge v%d.%d.%d ==\n", FW_MAYOR, FW_MENOR, FW_PARCHE);
    Serial.printf("device_id=%s boot_id=%lu seq_no=%lu uptime=%lus intervalo=%lus\n",
                  g_config.deviceId.c_str(), (unsigned long)g_bootId, (unsigned long)g_seqNo,
                  (unsigned long)uptimeSegundos(), (unsigned long)g_config.intervaloMuestreoS);
    const core::EpisodioReconexion& ep = diagnosticoReconexion().episodio();
    Serial.printf("wifi=%s rssi=%d dBm intentos_fallidos=%lu retardo=%lums diag=%d | mqtt=%s ca=%d aprov=%d "
                  "cert_cliente=%d\n",
                  wifi.conectado() ? "OK" : "NO", wifi.rssi(), (unsigned long)wifi.intentosFallidos(),
                  (unsigned long)wifi.retardoActualMs(), (ep.activo && ep.diagnostico) ? 1 : 0,
                  mqtt.conectado() ? "OK" : "NO", mqtt.caCargada() ? 1 : 0, mqtt.aprovisionado() ? 1 : 0,
                  mqtt.certificadoCliente() ? 1 : 0);
    // HU-08 esc. 3: episodio de reconexión persistente (en curso o el último).
    Serial.printf("reconexion: %s intentos=%lu etapa=%s reinicios=%lu desde=boot %lu +%lus\n",
                  ep.activo ? "EN_CURSO" : "cerrada", (unsigned long)ep.intentos,
                  core::nombreEtapaReconexion(ep.etapa) ? core::nombreEtapaReconexion(ep.etapa) : "-",
                  (unsigned long)ep.reinicios, (unsigned long)ep.desde.bootId, (unsigned long)ep.desde.uptimeS);
    Serial.printf("puerta: pendientes=%lu descartados=%lu | sht31 recuperaciones=%lu\n",
                  (unsigned long)bitacoraPuerta.pendientes(), (unsigned long)bitacoraPuerta.descartados(),
                  (unsigned long)sht31.recuperaciones());
    Serial.printf("flash_cifrada=%d arranque_seguro=%d\n", esp_flash_encryption_enabled() ? 1 : 0,
                  esp_secure_boot_enabled() ? 1 : 0);
    Serial.printf("reloj=%s espera_hora_connect=%lus | buffer: pendientes=%lu/%lu ocupacion=%u%% libres=%luKB "
                  "cuarentena=%lu\n",
                  relojSincronizado() ? "sntp_synced" : "unsynced",
                  (unsigned long)(mqtt.esperaHoraMs() / 1000), (unsigned long)buffer.pendientes(),
                  (unsigned long)buffer.capacidad(), (unsigned)buffer.ocupacionPct(),
                  (unsigned long)(buffer.bytesLibres() / 1024), (unsigned long)buffer.cuarentenados());
    Serial.printf("perdidas: total=%lu episodio=%lu abierto=%d | heap=%lu (min %lu)\n",
                  (unsigned long)p.total, (unsigned long)p.episodio, p.episodioAbierto ? 1 : 0,
                  (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap());
    const core::TiempoGuardado& t = g_tiempoGuardado;
    Serial.printf("guardado_local: n=%lu media=%lums min=%lums max=%lums sobre_5s=%lu fallidas=%lu | "
                  "<1s=%lu 1-2s=%lu 2-5s=%lu >5s=%lu\n",
                  (unsigned long)t.n, (unsigned long)t.mediaMs(), (unsigned long)(t.n ? t.minimoMs : 0),
                  (unsigned long)t.maximoMs, (unsigned long)t.sobreLimite, (unsigned long)t.fallidas,
                  (unsigned long)t.tramos[0], (unsigned long)t.tramos[1], (unsigned long)t.tramos[2],
                  (unsigned long)t.tramos[3]);
}

static void imprimirRssi() {
    if (!wifi.conectado()) {
        Serial.println("[C-5] Sin Wi-Fi: no hay RSSI que medir.");
        return;
    }
    long suma = 0;
    int minimo = 0, maximo = -200;
    const int n = 10;
    for (int i = 0; i < n; ++i) {
        const int v = WiFi.RSSI();
        suma += v;
        if (v < minimo) minimo = v;
        if (v > maximo) maximo = v;
        alimentarWatchdog();
        delay(200);
    }
    const long promedio = suma / n;
    Serial.printf("[C-5] SSID=%s canal=%d RSSI promedio=%ld dBm (min %d, max %d, n=%d) -> %s\n",
                  WiFi.SSID().c_str(), (int)WiFi.channel(), promedio, minimo, maximo, n,
                  promedio >= -65 ? "CONFORME (>= -65 dBm)" : "NO CONFORME (< -65 dBm)");
}

/// IOT-006: identidad TLS del nodo (clave generada aquí, CSR, certificado).
static void atenderComandoTls(const String& resto) {
    const int e = resto.indexOf(' ');
    const String accion = e < 0 ? resto : resto.substring(0, e);
    String args = e < 0 ? String() : resto.substring(e + 1);
    args.trim();
    if (accion == "csr") {
        String csr;
        bool claveNueva = false;
        switch (prepararCsr(g_config.deviceId, args == "nueva", csr, claveNueva)) {
            case ResultadoCsr::Generada: {
                if (claveNueva) {
                    core::ObjetoJSON d;
                    d.cadena("clave", "mqtt_key");
                    d.cadena("accion", "generar");
                    encolarEvento("config_modificada", d.cerrar());
                }
                Serial.printf("%s. CSR con CN=%s (firmarla con la CA de dispositivos, uso clientAuth):\n",
                              claveNueva ? "Clave nueva generada en el nodo" : "Clave existente",
                              g_config.deviceId.c_str());
                Serial.print(csr);
                break;
            }
            case ResultadoCsr::SinDeviceId:
                Serial.println("Sin device_id valido: aprovisionarlo antes de generar la CSR.");
                break;
            case ResultadoCsr::SinRadio:
                Serial.println("Wi-Fi apagado: configure wifi_ssid y reinicie (la clave usa el RNG con la "
                               "radio encendida).");
                break;
            default:
                Serial.println("No se pudo generar la clave o la CSR.");
                break;
        }
    } else if (accion == "certificado") {
        String motivo;
        if (instalarCertificadoCliente(g_config.deviceId, args, motivo)) {
            Serial.println("Certificado de cliente instalado. Reiniciar para conectar con TLS mutuo.");
            core::ObjetoJSON d;
            d.cadena("clave", "mqtt_cert");
            d.cadena("accion", "set");
            encolarEvento("config_modificada", d.cerrar());
        } else {
            Serial.printf("Certificado RECHAZADO (%s).\n", motivo.c_str());
        }
    } else if (accion == "borrar") {
        const bool ok = borrarCertificadoCliente();
        Serial.printf("tls borrar -> %s. Reiniciar para aplicar.\n", ok ? "OK" : "RECHAZADO");
        if (ok) {
            core::ObjetoJSON d;
            d.cadena("clave", "mqtt_cert");
            d.cadena("accion", "borrar");
            encolarEvento("config_modificada", d.cerrar());
        }
    } else {
        Serial.println("Uso: tls csr [nueva] | tls certificado <base64_der> | tls borrar");
    }
}

static void atenderConsola() {
    static String linea;
    while (Serial.available()) {
        const char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c != '\n') {
            // IOT-006: el certificado del nodo llega en una sola línea (base64).
            if (linea.length() < core::PEM_BASE64_MAXIMO + 32) linea += c;
            continue;
        }
        String cmd = linea;
        linea = "";
        cmd.trim();
        if (cmd.isEmpty()) continue;

        const int e1 = cmd.indexOf(' ');
        const String verbo = e1 < 0 ? cmd : cmd.substring(0, e1);
        String resto = e1 < 0 ? String() : cmd.substring(e1 + 1);
        resto.trim();

        // IOT-002: con la consola bloqueada solo se aceptan comandos de lectura
        // (y no la exportación de registros de la cuarentena).
        const bool hayClave = !g_huellaServicio.isEmpty();
        if (core::comandoRequiereDesbloqueo(std::string(verbo.c_str()), std::string(resto.c_str())) &&
            g_consola.bloqueada(g_aprovisionadoAlArrancar, hayClave, millis())) {
            Serial.println("Consola bloqueada: use 'desbloquear <clave_servicio>'.");
            continue;
        }

        if (verbo == "ayuda" || verbo == "help") {
            Serial.println("Comandos: estado | rssi | nvs set <clave> <valor> | nvs borrar <clave> | "
                           "tls csr [nueva] | tls certificado <base64_der> | tls borrar | "
                           "reiniciar | desbloquear <clave_servicio> | bloquear | cuarentena [<desde> [n]] | "
                           "volcado"
#if MODO_DEMO
                           " | demo excursion <temp_C> <n_lecturas>"
#endif
#if COMANDOS_BANCO
                           " | buffer llenar <n> | buffer cancelar | buffer descartar"
#endif
            );
            Serial.println("Claves NVS: wifi_ssid wifi_pass mqtt_host mqtt_token mqtt_relevo device_id "
                           "intervalo_s clave_servicio");
        } else if (verbo == "desbloquear") {
            if (!hayClave) {
                Serial.println("Sin clave de servicio: la consola no esta bloqueada.");
            } else if (!g_frenoConsola.puedeIntentar(millis())) {
                Serial.println("Demasiados intentos fallidos: espere 10 minutos.");
            } else if (core::claveServicioCorrecta(std::string(resto.c_str()),
                                                   std::string(g_huellaServicio.c_str()))) {
                g_frenoConsola.registrarAcierto();
                g_consola.desbloquear(millis());
                Serial.println("Consola desbloqueada durante 10 minutos ('bloquear' para cerrarla antes).");
                encolarEvento("consola_desbloqueada", "");
            } else {
                g_frenoConsola.registrarFallo(millis());
                Serial.println("Clave de servicio incorrecta.");
                if (g_frenoConsola.fallos() == core::FrenoIntentos::MAX_INTENTOS) {
                    core::ObjetoJSON d;
                    d.sinSigno("intentos", g_frenoConsola.fallos());
                    encolarEvento("consola_desbloqueo_fallido", d.cerrar());
                }
            }
        } else if (verbo == "bloquear") {
            g_consola.bloquear();
            Serial.println(hayClave ? "Consola bloqueada." : "Sin clave de servicio: no hay bloqueo que aplicar.");
        } else if (verbo == "tls") {
            atenderComandoTls(resto);
        } else if (verbo == "estado") {
            imprimirEstado();
        } else if (verbo == "cuarentena") {
            // HU-07 esc. 1: contadores y, por páginas acotadas, una línea JSON
            // por entrada (exportarla de un tirón tenía la tarea de red sin
            // atender MQTT durante segundos).
            core::PaginaCuarentena pagina;
            if (!core::parsearPaginaCuarentena(std::string(resto.c_str()), pagina)) {
                Serial.printf("Uso: cuarentena [<desde> [n]] (n <= %lu).\n",
                              (unsigned long)core::CUARENTENA_MAX_POR_PAGINA);
                continue;
            }
            const uint32_t v2 = buffer.entradasCuarentena();
            const uint32_t v1 = buffer.entradasCuarentenaV1();
            const uint32_t retenidos = buffer.retenidosEnCola();  // ADR-02: van al final
            const uint32_t total = v2 + v1 + retenidos;
            Serial.printf("[CUARENTENA] entradas=%lu (v2=%lu v1=%lu retenidos_en_cola=%lu) en_desborde=%lu "
                          "descartadas_sin_espacio=%lu\n",
                          (unsigned long)total, (unsigned long)v2, (unsigned long)v1, (unsigned long)retenidos,
                          (unsigned long)buffer.cuarentenaEnDesborde(), (unsigned long)buffer.cuarentenaDesbordada());
            if (buffer.cuarentenaDesbordada() > 0) {
                // HU-06 esc. 3: rango del último lote descartado (NVS, sobrevive al reinicio).
                const core::EstadoPerdidas pd = buffer.perdidas();
                Serial.printf("[CUARENTENA] ultimo_lote: %lu registro(s) desde %lu/%lu hasta %lu/%lu (boot_id/seq_no)\n",
                              (unsigned long)pd.descarteLote, (unsigned long)pd.descarteDesdeBoot,
                              (unsigned long)pd.descarteDesdeSeq, (unsigned long)pd.descarteBoot,
                              (unsigned long)pd.descarteSeq);
            }
            if (pagina.resumen) {
                Serial.printf("[CUARENTENA] exportar: 'cuarentena <desde> [n]' (consola desbloqueada, n <= %lu).\n",
                              (unsigned long)core::CUARENTENA_MAX_POR_PAGINA);
                continue;
            }
            const uint32_t n = buffer.exportarCuarentena(pagina.desde, pagina.n, [](const std::string& l) {
                Serial.print("[CUARENTENA] ");
                Serial.println(l.c_str());
                alimentarWatchdog();
            });
            const uint32_t siguiente = pagina.desde + n;
            if (siguiente < total) {
                Serial.printf("[CUARENTENA] %lu linea(s); siguiente: 'cuarentena %lu %lu'.\n", (unsigned long)n,
                              (unsigned long)siguiente, (unsigned long)pagina.n);
            } else {
                Serial.printf("[CUARENTENA] fin: %lu linea(s).\n", (unsigned long)n);
            }
        } else if (verbo == "volcado") {
            // HU-06 esc. 2: copia acotada de la partición (superbloque de
            // LittleFS) que se guardó en NVS antes de formatear.
            uint8_t v[core::TAM_VOLCADO_MONTAJE];
            if (BufferLittleFS::leerVolcadoMontaje(v)) {
                Serial.print("[VOLCADO] ");
                Serial.println(core::exportarVolcadoMontaje(v, sizeof(v)).c_str());
            } else {
                Serial.println("[VOLCADO] Sin volcado: LittleFS no ha fallado al montar.");
            }
        } else if (verbo == "rssi") {
            imprimirRssi();
        } else if (verbo == "reiniciar") {
            Serial.println("Reiniciando (DISCONNECT ordenado)...");
            // IOT-002: el DISCONNECT ordenado no dispara el LWT; el reinicio
            // manual se informa antes para que no pase desapercibido.
            if (mqtt.conectado()) publicarEventoDirecto("reinicio_manual", "");
            mqtt.desconectarOrdenadamente();  // HU-13 esc. 2: no dispara el LWT
            delay(200);
            ESP.restart();
        } else if (verbo == "nvs") {
            const int e2 = resto.indexOf(' ');
            const String accion = e2 < 0 ? resto : resto.substring(0, e2);
            String args = e2 < 0 ? String() : resto.substring(e2 + 1);
            args.trim();
            if (accion == "set") {
                const int e3 = args.indexOf(' ');
                const String clave = e3 < 0 ? args : args.substring(0, e3);
                String valor = e3 < 0 ? String() : args.substring(e3 + 1);
                // Los registros pendientes no llevan device_id: se pone al
                // enviarlos. Cambiar la identidad con la cola sin vaciar mandaría
                // lecturas reales como de otro equipo o, al volver del banco,
                // miles de sintéticos a cuarentena (BE-015).
                uint32_t pendientesForzados = 0;
                if (clave == "device_id") {
                    const bool forzar = valor.endsWith(" forzar");
                    if (forzar) {
                        valor.remove(valor.length() - 7);
                        valor.trim();
                    }
                    const uint32_t pendientes = buffer.pendientes();
                    if (!core::cambioDeviceIdPermitido(std::string(g_config.deviceId.c_str()),
                                                       std::string(valor.c_str()), pendientes, forzar)) {
                        Serial.printf("nvs set device_id RECHAZADO: hay %lu lecturas pendientes. Espere a que "
                                      "se entreguen"
#if COMANDOS_BANCO
                                      ", use 'buffer descartar'"
#endif
                                      " o fuerce con 'nvs set device_id <id> forzar'.\n",
                                      (unsigned long)pendientes);
                        continue;
                    }
                    pendientesForzados = pendientes;
                }
                const bool ok = guardarClaveNvs(clave, valor);
                // Nunca se hace eco del valor: el monitor serie acaba en anexos.
                Serial.printf("nvs set %s -> %s (valor no mostrado). Reiniciar para aplicar", clave.c_str(),
                              ok ? "OK" : "RECHAZADO");
                const bool esToken = clave == "mqtt_token" || clave == "mqtt_relevo";
                Serial.println(esToken ? "; el token se aplica sin reiniciar." : ".");
                if (ok && esToken) g_revisarTokenYa = true;
                if (ok) {
                    if (clave == "clave_servicio") g_huellaServicio = huellaClaveServicio();
                    // IOT-002: el cambio se informa (qué clave, nunca el valor).
                    core::ObjetoJSON d;
                    d.cadena("clave", std::string(clave.c_str()));
                    d.cadena("accion", "set");
                    // device_id cambiado con lecturas en cola: se enviarán con el nuevo.
                    if (pendientesForzados > 0) d.sinSigno("pendientes_forzados", pendientesForzados);
                    encolarEvento("config_modificada", d.cerrar());
                }
            } else if (accion == "borrar") {
                const bool ok = borrarClaveNvs(args);
                Serial.printf("nvs borrar %s -> %s\n", args.c_str(), ok ? "OK" : "RECHAZADO");
                if (ok) {
                    if (args == "clave_servicio") g_huellaServicio = String();
                    core::ObjetoJSON d;
                    d.cadena("clave", std::string(args.c_str()));
                    d.cadena("accion", "borrar");
                    encolarEvento("config_modificada", d.cerrar());
                }
            } else {
                Serial.println("Uso: nvs set <clave> <valor> | nvs borrar <clave>");
            }
#if MODO_DEMO
        } else if (verbo == "demo") {
            // demo excursion 12.5 4
            float temp = 12.5f;
            long n = 4;
            if (sscanf(resto.c_str(), "excursion %f %ld", &temp, &n) >= 1 && n > 0 && n <= 20 &&
                temp >= -40.0f && temp <= 60.0f) {
                g_demoTempCenti = (int16_t)(temp * 100.0f);
                g_demoRestantes = (uint32_t)n;
                Serial.printf("[DEMO] %.2f C SIMULADOS en las proximas %ld lecturas.\n", temp, n);
            } else {
                Serial.println("Uso: demo excursion <temp_C> <n_lecturas 1..20>");
            }
#endif
#if COMANDOS_BANCO
        } else if (verbo == "buffer") {
            // ADR-18: ensayo de saturación. Solo con un device_id de banco dado
            // de alta como demo: en un equipo normal el backend rechaza las
            // lecturas `simulated` (BE-015) y el nodo las pasa a cuarentena.
            long n = 0;
            if (resto == "cancelar") {
                g_bancoOrdenes.pedirCancelacion();
                Serial.println("[BANCO] cancelacion pedida: la confirma la tarea de captura.");
            } else if (resto == "descartar") {
                // Si el ensayo se corta a medias: sin esto, al volver a la
                // identidad real los sintéticos pendientes irían uno a uno a
                // cuarentena (BE-015). Antes se detiene el llenado y se espera a
                // que la tarea de captura lo confirme; si no, podría escribir
                // sintéticos después del descarte.
                g_bancoOrdenes.pedirCancelacion();
                const uint32_t inicio = millis();
                while (!g_bancoOrdenes.detenido() && millis() - inicio < 3000UL) {
                    alimentarWatchdog();
                    delay(20);
                }
                if (!g_bancoOrdenes.detenido()) {
                    Serial.println("[BANCO] El llenado no se detuvo: no se descarto nada; reintente.");
                } else {
                    const uint32_t descartados = buffer.descartarPendientes([]() {
                        alimentarWatchdog();
                        delay(1);  // cede la CPU a la captura entre tandas
                    });
                    Serial.printf("[BANCO] %lu registros pendientes descartados.\n", (unsigned long)descartados);
                    core::ObjetoJSON d;
                    d.cadena("clave", "buffer_sintetico");
                    d.cadena("accion", "descartar");
                    d.sinSigno("registros", descartados);
                    encolarEvento("config_modificada", d.cerrar());
                }
            } else if (sscanf(resto.c_str(), "llenar %ld", &n) == 1 && n > 0 &&
                       (uint32_t)n <= buffer.capacidad()) {
                g_bancoOrdenes.pedirLlenado((uint32_t)n);
                Serial.printf("[BANCO] %ld registros SINTETICOS (simulated=true, 5.00 C) desde boot=%lu "
                              "seq=%lu. 'buffer cancelar' para detener.\n",
                              n, (unsigned long)g_bootId, (unsigned long)(g_seqNo + 1));
                core::ObjetoJSON d;
                d.cadena("clave", "buffer_sintetico");
                d.cadena("accion", "llenar");
                d.sinSigno("registros", (uint32_t)n);
                encolarEvento("config_modificada", d.cerrar());
            } else {
                Serial.printf("Uso: buffer llenar <n 1..%lu> | buffer cancelar | buffer descartar\n",
                              (unsigned long)buffer.capacidad());
            }
#endif
        } else {
            Serial.printf("Comando desconocido: '%s' (escribir 'ayuda').\n", verbo.c_str());
        }
    }
}

// =========================================================================
// Red
// =========================================================================
static void publicarEventoDirecto(const char* tipo, const std::string& detalle) {
    const std::string json = core::serializarEvento(std::string(g_config.deviceId.c_str()), g_bootId,
                                                    tipo, epochAhora(), uptimeSegundos(),
                                                    baseTiempo(), detalle);
    if (mqtt.publicar(mqtt.topicoEventos(), json) != MQTTManager::Publicacion::Confirmada) {
        LOG_E("Red", "El broker no confirmo el evento '%s'.", tipo);
    }
}

/// HU-06 esc. 3: ninguna pérdida queda silenciosa. Aviso al cruzar el 80 %
/// y reporte del episodio de saturación con su periodo.
static void revisarAvisosBuffer() {
    uint8_t pct = 0;
    if (buffer.consumirAvisoOcupacion(pct)) {
        core::ObjetoJSON d;
        d.sinSigno("ocupacion_pct", pct);
        d.sinSigno("pendientes", buffer.pendientes());
        d.sinSigno("capacidad", buffer.capacidad());
        encolarEvento("buffer_80", d.cerrar());
        LOG_E("Buffer", "Ocupacion %u%% (umbral de aviso %u%%).", pct, BUFFER_UMBRAL_AVISO_PCT);
    }
    // El estado de pérdidas cambia con CADA muestra no almacenada. Se reporta
    // al abrir el episodio, al cerrarlo y, mientras siga abierto, como mucho
    // cada 10 min: si no, un nodo saturado inundaría la cola de eventos.
    static bool reportadoAbierto = false;
    static uint32_t ultimoReporteMs = 0;
    core::EstadoPerdidas p;
    if (buffer.consumirAvisoPerdidas(p)) {
        if (p.episodioAbierto && reportadoAbierto && millis() - ultimoReporteMs < 600000UL) return;
        reportadoAbierto = p.episodioAbierto;
        ultimoReporteMs = millis();
        core::ObjetoJSON d;
        d.sinSigno("perdidas_total", p.total);
        d.sinSigno("perdidas_episodio", p.episodio);
        d.booleano("episodio_abierto", p.episodioAbierto);
        d.sinSigno("desde_boot_id", p.desdeBoot);
        d.sinSigno("desde_seq_no", p.desdeSeq);
        if (p.desdeEpoch) d.cadena("desde", core::formatearISO8601(p.desdeEpoch));
        else              d.nulo("desde");
        d.sinSigno("hasta_boot_id", p.hastaBoot);
        d.sinSigno("hasta_seq_no", p.hastaSeq);
        if (p.hastaEpoch) d.cadena("hasta", core::formatearISO8601(p.hastaEpoch));
        else              d.nulo("hasta");
        d.cadena("causa", "buffer_lleno");
        encolarEvento("buffer_saturado", d.cerrar());
        LOG_E("Buffer", "Muestras no almacenadas: total=%lu, episodio=%lu (%s), seq %lu a %lu.",
              (unsigned long)p.total, (unsigned long)p.episodio, p.episodioAbierto ? "abierto" : "cerrado",
              (unsigned long)p.desdeSeq, (unsigned long)p.hastaSeq);
    }
}

/// HU-48: latido cada 5 min con el estado del buffer (datos pendientes y su
/// rango, pérdidas) y del enlace, para que el dashboard muestre la completitud
/// del registro. También sirve de evidencia de RSSI para el protocolo C-5.
/// Los campos se arman en core::detalleEstadoNodo (probado en el host).
static void publicarEstadoNodo(uint32_t pubacksSinAck, uint32_t acksHuellaAjena) {
    const core::EstadoPerdidas p = buffer.perdidas();
    core::DatosEstadoNodo d;
    d.pendientes = buffer.pendientes();
    d.ocupacionPct = buffer.ocupacionPct();
    d.capacidad = buffer.capacidad();
    d.fsTotalBytes = (uint32_t)buffer.bytesTotales();
    d.fsLibresBytes = (uint32_t)buffer.bytesLibres();
    d.perdidasTotal = p.total;
    d.cuarentena = buffer.cuarentenados();
    d.cuarentenaDesbordada = buffer.cuarentenaDesbordada();
    d.ultimoSeqNo = g_seqNo;
    d.rssiDbm = wifi.rssi();
    d.heapLibre = ESP.getFreeHeap();
    d.heapMinimo = ESP.getMinFreeHeap();
    d.intervaloS = g_config.intervaloMuestreoS;
    d.pubacksSinAck = pubacksSinAck;
    d.acksHuellaAjena = acksHuellaAjena;  // IOT-008
    d.eventosDescartados = eventosDescartados();
    d.relojSntp = relojSincronizado();
    d.saltosRelojRechazados = saltosRelojRechazados();  // IOT-007
    // HU-48 esc. 1: rango real de los pendientes (deja de ser estimado).
    buffer.extremosPendientes(d.primerPendiente, d.hayPrimerPendiente, d.ultimoPendiente, d.hayUltimoPendiente);
    d.reconexion = diagnosticoReconexion().episodio();  // HU-08 esc. 3
    d.puertaPendientes = bitacoraPuerta.pendientes();    // HU-04
    d.puertaDescartados = bitacoraPuerta.descartados();
    d.sht31Recuperaciones = sht31.recuperaciones();      // HU-02
    publicarEventoDirecto("estado_nodo", core::detalleEstadoNodo(d, baseTiempo()));
}

/// HU-04: publica los cambios de puerta guardados, el más antiguo primero.
/// Cada evento lleva el arranque y el uptime en que ocurrió, así que
/// `occurred_at` es la hora del cambio (null si ese arranque no tuvo SNTP).
/// Solo el PUBACK lo retira de la bitácora.
static void publicarEventosPuerta() {
    core::EventoPuerta e;
    int publicados = 0;
    while (publicados < 5 && bitacoraPuerta.primero(e)) {
        const std::string json =
            core::serializarEvento(std::string(g_config.deviceId.c_str()), e.bootId, "puerta", e.epoch, e.uptimeS,
                                   baseTiempo(), core::detalleEventoPuerta(e));
        alimentarWatchdog();
        if (mqtt.publicar(mqtt.topicoEventos(), json) != MQTTManager::Publicacion::Confirmada) return;
        bitacoraPuerta.confirmar(e.id);
        publicados++;
    }
}

/// HU-13 esc. 2: DISCONNECT voluntario precedido de su motivo. El DISCONNECT
/// no dispara el LWT, así que sin este evento la salida no quedaba explicada.
static void desconectarConAviso(const char* motivo) {
#if PUBLICAR_DESCONEXION_ORDENADA
    if (mqtt.conectado()) publicarEventoDirecto("desconexion_ordenada", core::detalleDesconexionOrdenada(motivo));
#else
    (void)motivo;
#endif
    mqtt.desconectarOrdenadamente();
}

/// HU-08 esc. 3: un intento de reconexión falló (Wi-Fi o broker).
static void anotarFalloReconexion(core::EtapaReconexion etapa) {
    core::SeguimientoReconexion& diag = diagnosticoReconexion();
    if (diag.registrarFallo(etapa, marcaAhora(g_bootId))) {
        LOG_E("Red", "DIAGNOSTICO: %lu intentos de reconexion fallidos (ultimo: %s). AP ausente, credenciales "
                     "invalidas o broker inalcanzable. La captura offline continua.",
              (unsigned long)diag.episodio().intentos, core::nombreEtapaReconexion(etapa));
    }
}

static void publicarEventosPendientes() {
    EventoPendiente e;
    int publicados = 0;
    while (publicados < 5 && tomarEvento(e)) {
        const std::string json = core::serializarEvento(
            std::string(g_config.deviceId.c_str()), g_bootId, e.tipo.c_str(), e.epoch, e.uptimeS,
            baseTiempo(), e.detalleJSON);
        alimentarWatchdog();
        if (mqtt.publicar(mqtt.topicoEventos(), json) != MQTTManager::Publicacion::Confirmada) {
            devolverEvento(e);  // se reintenta en la próxima pasada
            return;
        }
        publicados++;
    }
}

/// HU-44 esc. 2: relee el token de NVS; si cambió (rotación o revocación
/// aplicada por el administrador), cierra con DISCONNECT ordenado y reconecta
/// con la credencial nueva SIN reiniciar: boot_id, seq_no y buffer siguen.
static void revisarRotacionToken() {
    if (g_config.identidadBloqueada) return;  // IOT-005: nunca se entrega un token
    if (g_relevoEnPrueba) return;  // prepararTokenConexion ya relee NVS en cada intento
    const String nuevo = releerTokenMqtt();
    if (nuevo == mqtt.token() || nuevo.isEmpty()) return;
    LOG_I("Red", "Token MQTT rotado en NVS: reconexion ordenada sin reiniciar (HU-44).");
    desconectarConAviso("rotacion_credencial");  // DISCONNECT limpio: no dispara el LWT
    mqtt.actualizarToken(nuevo);
    encolarEvento("credencial_rotada", "");
}

/// HU-44: antes de cada conexión elige el token. Con relevo cargado se prueba
/// PRIMERO: si el broker ya lo acepta, el token anterior se borra al conectar
/// (consolidarTokenRelevo) y no queda como respaldo.
static void prepararTokenConexion() {
    if (g_config.identidadBloqueada) return;  // IOT-005
    const String vigente = releerTokenMqtt();
    const String relevo = leerTokenRelevo();
    const bool usarRelevo = core::elegirTokenConexion(std::string(vigente.c_str()), std::string(relevo.c_str()),
                                                      g_relevoRechazado) == core::TokenConexion::Relevo;
    const String& token = usarRelevo ? relevo : vigente;
    if (token != mqtt.token()) mqtt.actualizarToken(token);
    g_relevoEnPrueba = usarRelevo;
}

/// HU-44: la conexión falló. Devuelve true si conviene reintentar enseguida
/// con el otro token (rechazo por credencial con relevo cargado).
static bool tratarRechazoConexion(int codigoConnack) {
    if (g_config.identidadBloqueada || !core::rechazoPorCredencial(codigoConnack)) return false;
    if (g_relevoEnPrueba) {
        // La consola de EMQX aún tiene el token anterior: se sigue con él.
        LOG_I("Red", "Broker rechazo el token de relevo (CONNACK %d): se sigue con el vigente (HU-44).",
              codigoConnack);
        g_relevoRechazado = true;
        return true;
    }
    if (core::debeUsarRelevo(codigoConnack, std::string(mqtt.token().c_str()),
                             std::string(leerTokenRelevo().c_str()))) {
        // El vigente ya no vale (la consola cambió): se vuelve a probar el relevo.
        LOG_I("Red", "Broker rechazo el token vigente (CONNACK %d): se prueba el relevo (HU-44).", codigoConnack);
        g_relevoRechazado = false;
        return true;
    }
    return false;
}

/// HU-44: conectado con el vigente y con un relevo cargado: se cierra la sesión
/// para probarlo. Cubre el caso en que el backend no pudo expulsar la sesión al
/// confirmar la consola (cambiar la contraseña no cierra sesiones abiertas).
static void sondearRelevo() {
    if (g_config.identidadBloqueada || !mqtt.conectado() || g_relevoEnPrueba) return;
    const String relevo = leerTokenRelevo();
    if (relevo.isEmpty() || relevo == mqtt.token()) return;
    LOG_I("Red", "Token de relevo pendiente: reconexion ordenada para probarlo (HU-44).");
    g_relevoRechazado = false;
    desconectarConAviso("prueba_relevo");  // DISCONNECT limpio: no dispara el LWT
}

/// Tras conectar: si conectó con el relevo, pasa a ser el token vigente en NVS.
static void consolidarTokenRelevo() {
    if (!g_relevoEnPrueba) {
        g_relevoRechazado = false;  // la próxima reconexión vuelve a probar el relevo
        return;
    }
    g_relevoEnPrueba = false;
    // revisarRotacionToken() pudo volver al token de NVS entre tanto: solo se
    // promueve si la sesión abierta es la del relevo.
    if (mqtt.token() != leerTokenRelevo()) return;
    if (!promoverTokenRelevo(mqtt.token())) {
        LOG_E("Red", "No se pudo guardar el token de relevo como vigente en NVS.");
        return;
    }
    core::ObjetoJSON d;
    d.cadena("origen", "relevo");
    encolarEvento("credencial_rotada", d.cerrar());
}

/// IOT-004: confirma la imagen en prueba cuando el nodo demostró que funciona;
/// si no lo logra en el plazo, la invalida y el bootloader vuelve a la anterior.
static void verificarArranqueOTA() {
    if (!g_imagenAPrueba) return;
    // HU-09 esc. 2: el tiempo con el CONNECT retenido por falta de hora no
    // cuenta; revertir en un local sin NTP volvería a una imagen que conecta
    // sin comprobar la vigencia del certificado (ADR-14).
    static bool prorrogaAvisada = false;
    switch (core::evaluarArranque(true, g_capturoLectura, g_conectoBroker, millis(),
                                  OTA_PLAZO_VERIFICACION_MS, mqtt.retenidoSinHoraMs())) {
        case core::DecisionArranque::Confirmar: {
            confirmarImagen();
            g_imagenAPrueba = false;
            LOG_I("OTA", "Imagen v%d.%d.%d confirmada en %s.", FW_MAYOR, FW_MENOR, FW_PARCHE,
                  particionEnEjecucion());
            core::ObjetoJSON d;
            d.cadena("firmware_version", core::textoVersionFirmware(FW_MAYOR, FW_MENOR, FW_PARCHE));
            d.cadena("particion", particionEnEjecucion());
            encolarEvento("ota_confirmada", d.cerrar());
            break;
        }
        case core::DecisionArranque::Revertir:
            LOG_E("OTA", "La imagen nueva no capturo y conecto a tiempo: se revierte a la anterior.");
            desconectarConAviso("ota_revertida");
            revertirImagen();  // no vuelve
            break;
        case core::DecisionArranque::ProrrogaSinHora:
            if (!prorrogaAvisada) {
                prorrogaAvisada = true;
                LOG_E("OTA", "Imagen a prueba sin hora SNTP tras %lu s: no se confirma ni se revierte; el plazo "
                             "corre solo con hora (HU-09, ADR-14).",
                      (unsigned long)(millis() / 1000));
            }
            break;
        default:
            break;
    }
}

/// HU-44: responde el desafío de posesión firmando con el token de la sesión
/// actual. Si el broker rechazó el relevo y el nodo entró con el token
/// anterior, la firma no coincide y el backend sigue reteniendo: eso es lo que
/// se quiere cuando la consola no se cambió.
static void atenderDesafioPosesion() {
    std::string nonce;
    if (!mqtt.tomarDesafioPosesion(nonce)) return;
    core::ObjetoJSON d;
    d.cadena("nonce", nonce);
    d.cadena("hmac", core::respuestaPosesion(std::string(mqtt.token().c_str()),
                                             std::string(g_config.deviceId.c_str()), nonce));
    publicarEventoDirecto("prueba_posesion", d.cerrar());
    LOG_I("MQTT", "Desafio de posesion respondido.");
}

/// HU-44: con el drenaje detenido por falta de acuse, publica la última
/// captura (una vez por lectura) para que el backend aplique la regla 2-8 °C
/// aunque retenga la telemetría. No libera ni reemplaza ningún registro.
static void publicarLecturaVigente(bool drenajeDetenido, uint32_t& ultimoSeqPublicado) {
    if (!drenajeDetenido || buffer.pendientes() == 0) return;
    core::RegistroLectura r;
    if (!leerUltimaCaptura(r) || r.seqNo == ultimoSeqPublicado) return;
    ultimoSeqPublicado = r.seqNo;
    publicarEventoDirecto("lectura_vigente", core::detalleLecturaVigente(r));
}

/// IOT-004: ejecuta una orden OTA recibida (validada al recibirla).
static void atenderOrdenOTA() {
    std::string motivo;
    if (mqtt.tomarRechazoOTA(motivo)) {
        core::ObjetoJSON d;
        d.cadena("motivo", motivo);
        publicarEventoDirecto("ota_rechazada", d.cerrar());
    }
    core::OrdenOTA orden;
    if (!mqtt.tomarOrdenOTA(orden)) return;
    if (g_imagenAPrueba) {
        // Una imagen sin confirmar no instala otra encima: se perdería la vuelta atrás.
        core::ObjetoJSON d;
        d.cadena("version", orden.version);
        d.cadena("motivo", "imagen_en_prueba");
        publicarEventoDirecto("ota_rechazada", d.cerrar());
        return;
    }
    {
        core::ObjetoJSON d;
        d.cadena("version", orden.version);
        publicarEventoDirecto("ota_iniciada", d.cerrar());
    }
    LOG_I("OTA", "Descargando v%s (%lu bytes)...", orden.version.c_str(), (unsigned long)orden.tamano);
    const ResultadoOTA resultado = instalarOTA(orden, mqtt.caPem());
    core::ObjetoJSON d;
    d.cadena("version", orden.version);
    d.cadena("resultado", nombreResultadoOTA(resultado));
    if (resultado != ResultadoOTA::Instalada) {
        LOG_E("OTA", "Actualizacion a v%s no aplicada (%s).", orden.version.c_str(), nombreResultadoOTA(resultado));
        publicarEventoDirecto(resultado == ResultadoOTA::VersionNoPosterior ? "ota_rechazada" : "ota_fallida",
                              d.cerrar());
        return;
    }
    publicarEventoDirecto("ota_instalada", d.cerrar());
    LOG_I("OTA", "v%s instalada: reinicio para arrancarla a prueba.", orden.version.c_str());
    mqtt.desconectarOrdenadamente();
    delay(200);
    ESP.restart();
}

static void taskRed(void*) {
    suscribirTareaAlWatchdog("Red");
    static TransmisorMQTT transmisor(mqtt, g_config.deviceId, buffer.persistenciaSello());
    core::Backoff backoffDrenaje(DRENAJE_REINTENTO_BASE_MS, DRENAJE_REINTENTO_MAX_MS, 2);
    uint32_t ultimoDrenajeMs = 0;
    bool drenajeEnEspera = false;
    uint32_t ultimoSeqVigente = 0;  // HU-44: última muestra `lectura_vigente`
    bool sesionAnunciada = false;
    uint32_t ultimaRevisionTokenMs = millis();
    uint32_t ultimoEstadoMs = millis();
    wifi.configurar(g_config.wifiSsid, g_config.wifiPassword);
    wifi.begin();

    for (;;) {
        alimentarWatchdog();
        atenderConsola();
        // Sin red también: el aviso del 80 % y la saturación quedan en el log
        // local y encolados; se publican al volver la conexión.
        revisarAvisosBuffer();

        uint32_t epochSync = 0;
        if (consumirAvisoSincronizacion(epochSync)) {
            LOG_I("Reloj", "SNTP sincronizado: %s", core::formatearISO8601(epochSync).c_str());
        }
        verificarArranqueOTA();
        if (consumirAvisoSaltoRechazado()) {
            LOG_E("Reloj", "SNTP respondio una hora que salta mas de %lu s respecto de este arranque: "
                           "descartada (total %lu).", (unsigned long)core::TOLERANCIA_SALTO_RELOJ_S,
                  (unsigned long)saltosRelojRechazados());
        }

        // HU-08: backoff exponencial 1 s → 60 s; la captura sigue en la
        // otra tarea aunque la red no vuelva nunca.
        const uint32_t fallosWifi = wifi.fallosTotales();
        if (!wifi.mantener()) {
            if (sesionAnunciada) diagnosticoReconexion().marcarDesconexion(marcaAhora(g_bootId));
            if (wifi.fallosTotales() != fallosWifi) anotarFalloReconexion(core::EtapaReconexion::WiFi);
            sesionAnunciada = false;
            delay(200);
            continue;
        }
        arrancarSNTP();

        // HU-44: rotación/revocación del token sin reiniciar. Va ANTES de
        // conectar: un nodo rechazado por credencial revocada debe poder
        // recoger el token nuevo sin tener una sesión activa.
        if (g_revisarTokenYa || millis() - ultimaRevisionTokenMs >= 300000UL) {
            g_revisarTokenYa = false;
            ultimaRevisionTokenMs = millis();
            revisarRotacionToken();
            sondearRelevo();
        }

        // HU-09: canal MQTT sobre TLS con la CA validada. Sin CA o sin
        // credenciales, fallo cerrado: no hay alternativa en texto plano.
        if (!mqtt.conectado()) {
            if (sesionAnunciada) diagnosticoReconexion().marcarDesconexion(marcaAhora(g_bootId));
            sesionAnunciada = false;
            prepararTokenConexion();
            const uint32_t fallosBroker = mqtt.fallosTotales();
            const bool ok = mqtt.conectar();
            alimentarWatchdog();  // handshake TLS + CONNACK: el tramo más largo
            if (!ok) {
                if (mqtt.fallosTotales() != fallosBroker) anotarFalloReconexion(core::EtapaReconexion::Broker);
                // HU-44: rechazo por credencial con relevo cargado → se
                // reintenta enseguida con el otro token; si no, la espera normal.
                if (!tratarRechazoConexion(mqtt.ultimoCodigoRetorno())) delay(500);
                continue;
            }
            consolidarTokenRelevo();
            g_conectoBroker = true;  // IOT-004: autodiagnóstico
            // HU-08 esc. 3: la sesión volvió; el episodio se cierra y, si llegó
            // al umbral o el nodo reinició en medio, se reporta.
            core::EpisodioReconexion cerrado;
            if (diagnosticoReconexion().registrarConexion(marcaAhora(g_bootId), cerrado)) {
                encolarEvento("wifi_reconexion_prolongada",
                              core::detalleReconexionProlongada(cerrado, diagnosticoReconexion().umbral(),
                                                                baseTiempo()));
            }
        }
        if (!sesionAnunciada) {
            // HU-13 esc. 3: el nodo anuncia que volvió a estar en línea.
            core::ObjetoJSON d;
            d.entero("rssi_dbm", wifi.rssi());
            d.sinSigno("pendientes", buffer.pendientes());
            d.cadena("firmware_version", core::textoVersionFirmware(FW_MAYOR, FW_MENOR, FW_PARCHE));
            publicarEventoDirecto("online", d.cerrar());
            backoffDrenaje.registrarExito();
            drenajeEnEspera = false;
            sesionAnunciada = true;
        }
        mqtt.loop();
        atenderOrdenOTA();
        atenderDesafioPosesion();

        publicarEventosPendientes();
        publicarEventosPuerta();  // HU-04: los cambios guardados en LittleFS

        // HU-07: drenaje FIFO con acuse lógico. Si el backend no acusa, se
        // espera con backoff para no republicar en ráfaga.
        if (!drenajeEnEspera || backoffDrenaje.debeIntentar(millis(), ultimoDrenajeMs)) {
            ultimoDrenajeMs = millis();
            const core::ResumenDrenaje r = buffer.drenar(transmisor, DRENAJE_MAX_POR_CICLO);
#if COMANDOS_BANCO
            reportarDrenajeBanco(r.confirmados);
#endif
            if (r.detenido) {
                if (drenajeEnEspera) backoffDrenaje.registrarFallo();
                drenajeEnEspera = true;
            } else {
                backoffDrenaje.registrarExito();
                drenajeEnEspera = false;
            }
            if (r.corruptos + r.rechazados + r.invalidos + r.retenidosMigrados > 0) {
                core::ObjetoJSON d;
                d.sinSigno("corruptos", (uint32_t)r.corruptos);
                d.sinSigno("rechazados_backend", (uint32_t)r.rechazados);
                d.sinSigno("invalidos", (uint32_t)r.invalidos);
                d.sinSigno("cuarentena_total", buffer.cuarentenados());
                d.sinSigno("cuarentena_entradas", buffer.entradasCuarentena());
                d.sinSigno("cuarentena_en_desborde", buffer.cuarentenaEnDesborde());
                d.sinSigno("cuarentena_desbordada", buffer.cuarentenaDesbordada());
                // HU-07 esc. 1: límite físico alcanzado; la evidencia persistente
                // (total e identidad del último) va también en estado_nodo.
                d.sinSigno("descartados_sin_espacio", (uint32_t)r.descartadosSinEspacio);
                // ADR-02: sin sitio se retienen en su segmento (no se borran).
                d.sinSigno("retenidos_sin_espacio", (uint32_t)r.retenidosSinEspacio);
                d.sinSigno("retenidos_en_cola", buffer.retenidosEnCola());
                d.sinSigno("retenidos_migrados", (uint32_t)r.retenidosMigrados);
                d.sinSigno("retenidos_desalojados", buffer.retenidosDesalojados());
                if (r.retenidosSinEspacio > 0) {
                    LOG_E("Red", "%d registro(s) sin espacio en cuarentena: retenidos en su segmento "
                                 "(%lu en total); la FIFO sigue.", r.retenidosSinEspacio,
                          (unsigned long)buffer.retenidosEnCola());
                }
                if (r.descartadosSinEspacio > 0) {
                    const core::EstadoPerdidas p = buffer.perdidas();
                    d.sinSigno("ultimo_descartado_boot_id", p.descarteBoot);
                    d.sinSigno("ultimo_descartado_seq_no", p.descarteSeq);
                    // HU-06 esc. 3: rango del último lote (un segmento retenido desalojado son varios).
                    d.sinSigno("ultimo_lote_desde_boot_id", p.descarteDesdeBoot);
                    d.sinSigno("ultimo_lote_desde_seq_no", p.descarteDesdeSeq);
                    d.sinSigno("ultimo_lote_registros", p.descarteLote);
                    d.cadena("ultimo_descartado_motivo",
                             core::nombreMotivoCuarentena((core::MotivoCuarentena)p.descarteMotivo));
                    LOG_E("Red", "%d registro(s) sin espacio en cuarentena ni en su desborde: descartados "
                                 "(total historico %lu).", r.descartadosSinEspacio,
                          (unsigned long)buffer.cuarentenaDesbordada());
                }
                encolarEvento("registros_en_cuarentena", d.cerrar());
            }
            // HU-07 esc. 1: cuarentena nominal llena → desborde; la FIFO sigue.
            // Se avisa una vez por episodio, no en cada drenaje.
            static bool avisadaCuarentenaLlena = false;
            if (r.cuarentenaLlena && !avisadaCuarentenaLlena) {
                core::ObjetoJSON d;
                d.sinSigno("cuarentena_entradas", buffer.entradasCuarentena());
                d.sinSigno("cuarentena_en_desborde", buffer.cuarentenaEnDesborde());
                d.sinSigno("cuarentena_desbordada", buffer.cuarentenaDesbordada());
                d.sinSigno("pendientes", buffer.pendientes());
                d.booleano("cuarentena_llena", true);
                encolarEvento("registros_en_cuarentena", d.cerrar());
                LOG_E("Red", "Cuarentena llena: lo siguiente va al desborde; la FIFO no se detiene.");
            }
            if (r.corruptos + r.rechazados + r.invalidos > 0) avisadaCuarentenaLlena = r.cuarentenaLlena;
            if (r.confirmados > 0) {
                LOG_I("Red", "%d lectura(s) con acuse logico; quedan %lu.", r.confirmados,
                      (unsigned long)buffer.pendientes());
            }
        }

        publicarLecturaVigente(drenajeEnEspera, ultimoSeqVigente);

        // HU-48: latido de estado (pendientes, pérdidas, enlace).
        if (millis() - ultimoEstadoMs >= INTERVALO_ESTADO_MS) {
            ultimoEstadoMs = millis();
            publicarEstadoNodo(transmisor.pubacksSinAck(), transmisor.acksConHuellaAjena());
        }
        delay(50);
    }
}

// =========================================================================
// Arranque
// =========================================================================
void setup() {
    Serial.begin(115200);
    delay(300);
    const esp_reset_reason_t motivo = esp_reset_reason();

    inicializarWatchdog();
    iniciarEventos();
    g_config = cargarConfiguracion();
    g_bootId = cargarEIncrementarBootId();
    iniciarReloj(g_bootId);
    // HU-08 esc. 3: un episodio de reconexión abierto antes del reinicio sigue
    // (y cuenta este reinicio).
    diagnosticoReconexion().montar(g_bootId);

    // Línea fija de arranque: la usa analizar_ensayo.py para contar reinicios.
    Serial.printf("[BOOT] boot_id=%lu reset=%s fw=v%d.%d.%d device=%s intervalo_s=%lu mc38=%d "
                  "demo=%d credenciales=%s\n",
                  (unsigned long)g_bootId, nombreReinicio(motivo), FW_MAYOR, FW_MENOR, FW_PARCHE,
                  g_config.deviceId.c_str(), (unsigned long)g_config.intervaloMuestreoS,
                  MC38_INSTALADO, MODO_DEMO, g_config.origen.c_str());

    bool formateado = false;
    core::InformeMontaje informe;
    if (!buffer.begin(formateado, informe, g_bootId)) {
        LOG_E("Setup", "LittleFS inutilizable: cada lectura se contara como perdida.");
    } else if (formateado) {
        LOG_E("Setup", "LittleFS no montaba y se formateo: buffer vacio.");
    }
    bitacoraPuerta.begin();  // HU-04: después de montar LittleFS

    // IOT-009: sin Flash Encryption las lecturas pendientes pueden leerse y
    // alterarse con acceso físico (su CRC32 solo detecta errores accidentales).
    if (!esp_flash_encryption_enabled()) {
        LOG_E("Setup", "Flash SIN cifrar (firmware de desarrollo): el buffer de lecturas no esta protegido "
                       "frente a acceso fisico. En campo usar el entorno 'produccion'.");
    }

    // IOT-004: ¿arranca una imagen recién instalada por OTA? ¿se revirtió una?
    g_imagenAPrueba = imagenEnPrueba();
    if (g_imagenAPrueba) {
        LOG_I("OTA", "Imagen v%d.%d.%d A PRUEBA en %s: se confirma al capturar y conectar.",
              FW_MAYOR, FW_MENOR, FW_PARCHE, particionEnEjecucion());
    }
    if (consumirAvisoReversion()) {
        core::ObjetoJSON d;
        d.cadena("firmware_version", core::textoVersionFirmware(FW_MAYOR, FW_MENOR, FW_PARCHE));
        d.cadena("particion", particionEnEjecucion());
        encolarEvento("ota_revertida", d.cerrar());
    }

    // IOT-002: la consola de escritura se bloquea en un nodo aprovisionado
    // con clave de servicio.
    g_huellaServicio = huellaClaveServicio();
    g_aprovisionadoAlArrancar = g_config.credencialesCompletas();
    if (g_aprovisionadoAlArrancar && g_huellaServicio.isEmpty()) {
        LOG_E("Setup", "Consola de escritura ABIERTA: defina 'nvs set clave_servicio <clave>' para "
                       "bloquearla en este nodo aprovisionado.");
    }

    // IOT-005: con la identidad bloqueada no se entrega token al cliente MQTT:
    // queda "no aprovisionado" (fallo cerrado) y las lecturas siguen en LittleFS.
    // g_bootId ya está calculado (arriba): el LWT lleva el arranque de esta sesión (HU-13).
    mqtt.alEsperarAck(atenderDesafioPosesion);
    mqtt.configurar(g_config.mqttHost, g_config.deviceId,
                    g_config.identidadBloqueada ? String() : g_config.mqttToken, g_bootId);
    // IOT-006: con certificado de cliente el broker liga la conexión a la clave
    // del nodo; el token por sí solo deja de bastar donde el backend lo exige.
    if (!g_config.identidadBloqueada) {
        String certPem, clavePem;
        if (cargarCertificadoCliente(g_config.deviceId, certPem, clavePem)) {
            mqtt.configurarCertificadoCliente(certPem, clavePem);
            LOG_I("Setup", "Certificado de cliente instalado: TLS mutuo con el broker.");
        }
    }
    if (g_config.identidadBloqueada) {
        LOG_E("Setup", "FIRMWARE DEMO sobre un nodo con device_id productivo en NVS: NO se publica. "
                       "Instale el firmware de produccion o use una placa de demostracion.");
    } else if (!g_config.credencialesCompletas()) {
        LOG_E("Setup", "Nodo SIN aprovisionar: captura y guarda en LittleFS, pero no publica. "
                       "Ver 'ayuda' en esta consola.");
    }

    ds18b20.begin();
    sht31.begin();
#if MC38_INSTALADO
    mc38.begin();
#endif
#if MODO_DEMO
    pinMode(PIN_BOTON_DEMO, INPUT_PULLUP);
    LOG_I("DEMO", "FIRMWARE DE DEMOSTRACION: mantener BOOT 1 s = excursion simulada.");
#endif

    {
        core::ObjetoJSON d;
        d.cadena("reset_reason", nombreReinicio(motivo));
        d.cadena("firmware_version", core::textoVersionFirmware(FW_MAYOR, FW_MENOR, FW_PARCHE));
        d.sinSigno("intervalo_s", g_config.intervaloMuestreoS);
        d.booleano("mc38_instalado", MC38_INSTALADO != 0);
        d.booleano("fs_formateado", formateado);
        // HU-06 esc. 2: montaje con reintentos y evidencia persistente en NVS.
        const core::InformeMontajeFS& fs = buffer.informeSistemaArchivos();
        d.cadena("fs_montaje", core::nombreResultadoMontaje(fs.resultado));
        d.sinSigno("fs_intentos_fallidos", fs.intentosFallidos);
        d.sinSigno("fs_formateos_total", fs.evidencia.formateos);
        d.booleano("fs_evidencia_persistida", fs.evidenciaPersistida);
        d.booleano("fs_volcado_guardado", fs.volcadoGuardado);  // antes de formatear
        d.sinSigno("fs_volcado_bytes", fs.volcadoBytes);
        // HU-06 esc. 2: registros válidos rescatados en crudo antes de formatear.
        if (formateado) {
            d.sinSigno("fs_rescatados", fs.rescatadosHallados);
            d.sinSigno("fs_rescatados_repuestos", buffer.rescatadosRepuestos());
            d.sinSigno("fs_rescate_crc_invalido", fs.rescateCorruptos);
            d.sinSigno("fs_rescate_fuera_de_tope", fs.rescateFueraDeTope);
            d.booleano("fs_rescate_completo", fs.rescateCompleto);
        }
        d.booleano("consola_protegida", g_aprovisionadoAlArrancar && !g_huellaServicio.isEmpty());
        d.cadena("particion", particionEnEjecucion());  // IOT-004
        d.booleano("certificado_cliente", mqtt.certificadoCliente());  // IOT-006
        // IOT-009: el buffer de lecturas solo está protegido frente a acceso
        // físico con la flash cifrada; el backend ve qué nodos no lo están.
        d.booleano("flash_cifrada", esp_flash_encryption_enabled());
        d.booleano("arranque_seguro", esp_secure_boot_enabled());
        d.booleano("imagen_a_prueba", g_imagenAPrueba);
        d.sinSigno("pendientes_recuperados", informe.pendientes);
        d.sinSigno("segmentos_con_cola_parcial", informe.segmentosConColaParcial);
        d.sinSigno("bytes_parciales_ignorados", informe.bytesParcialesIgnorados);
        d.booleano("cursor_reconstruido", informe.cursorReconstruido);
        encolarEvento("arranque", d.cerrar());
    }

    xTaskCreatePinnedToCore(taskCaptura, "Captura", 8192, nullptr, 3, nullptr, 1);
    xTaskCreatePinnedToCore(taskRed, "Red", 16384, nullptr, 2, nullptr, 1);
}

void loop() {
    // Todo corre en las tareas. loopTask no está suscrita al watchdog.
    delay(1000);
}
