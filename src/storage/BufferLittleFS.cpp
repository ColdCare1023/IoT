#include "BufferLittleFS.h"

#include <LittleFS.h>
#include <Preferences.h>
#include <esp_partition.h>

#include <cstdlib>

#include "../config.h"

static const char* const DIR_BASE = "/tt";
static const char* const DIR_COLA = "/tt/q";
// HU-07 esc. 1: entradas v2 (96 B, con el motivo del backend). La v1 (44 B)
// de un firmware previo queda intacta en su archivo y se exporta igual.
static const char* const RUTA_CUARENTENA = "/tt/cuarentena2.bin";
static const char* const RUTA_CUARENTENA_V1 = "/tt/cuarentena.bin";

static core::ConfigCola configCola() {
    core::ConfigCola c;
    c.registrosPorSegmento = BUFFER_REGISTROS_POR_SEGMENTO;
    c.maxSegmentos = BUFFER_MAX_SEGMENTOS;
    c.umbralAvisoPct = BUFFER_UMBRAL_AVISO_PCT;
    c.umbralRearmePct = BUFFER_UMBRAL_REARME_PCT;
    c.maxRegistrosCuarentena = BUFFER_MAX_CUARENTENA;
    c.reservaBytesLibres = BUFFER_RESERVA_BYTES;
    c.retenerSinEspacio = BUFFER_RETENER_SIN_ESPACIO != 0;
    c.maxSegmentosRetenidos = BUFFER_MAX_SEGMENTOS_RETENIDOS;
    return c;
}

static String rutaSegmento(uint32_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s/%08lu.bin", DIR_COLA, (unsigned long)id);
    return String(buf);
}

static String rutaMeta(const char* nombre) {
    return String(DIR_BASE) + "/" + nombre + ".bin";
}

// =========================================================================
// Adaptador LittleFS
// =========================================================================

std::vector<uint32_t> BufferLittleFS::AlmacenLittleFS::listarSegmentos() {
    std::vector<uint32_t> ids;
    File dir = LittleFS.open(DIR_COLA);
    if (!dir || !dir.isDirectory()) return ids;
    File f = dir.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            // name() es el nombre base en el core 2.0.x: "00000042.bin".
            const char* nombre = f.name();
            const char* base = strrchr(nombre, '/');
            base = base != nullptr ? base + 1 : nombre;
            char* fin = nullptr;
            const unsigned long id = strtoul(base, &fin, 10);
            if (fin != nullptr && fin - base == 8 && strcmp(fin, ".bin") == 0 && id > 0) {
                ids.push_back((uint32_t)id);
            }
        }
        f.close();  // sin esto se agotan los descriptores de la VFS
        f = dir.openNextFile();
    }
    dir.close();
    return ids;
}

size_t BufferLittleFS::AlmacenLittleFS::tamanoSegmento(uint32_t id) {
    const String ruta = rutaSegmento(id);
    if (!LittleFS.exists(ruta)) return 0;
    File f = LittleFS.open(ruta, "r");
    if (!f) return 0;
    const size_t t = f.size();
    f.close();
    return t;
}

size_t BufferLittleFS::AlmacenLittleFS::anexar(uint32_t id, const uint8_t* datos, size_t longitud) {
    File f = LittleFS.open(rutaSegmento(id), "a");
    if (!f) return 0;
    const size_t escritos = f.write(datos, longitud);
    f.close();  // LittleFS confirma los datos al cerrar
    return escritos;
}

bool BufferLittleFS::AlmacenLittleFS::leer(uint32_t id, size_t desplazamiento, uint8_t* datos,
                                           size_t longitud) {
    File f = LittleFS.open(rutaSegmento(id), "r");
    if (!f) return false;
    bool ok = f.seek(desplazamiento) && f.read(datos, longitud) == longitud;
    f.close();
    return ok;
}

bool BufferLittleFS::AlmacenLittleFS::borrarSegmento(uint32_t id) {
    return LittleFS.remove(rutaSegmento(id));
}

bool BufferLittleFS::AlmacenLittleFS::leerMeta(const char* nombre, uint8_t* datos, size_t longitud) {
    const String ruta = rutaMeta(nombre);
    if (!LittleFS.exists(ruta)) return false;
    File f = LittleFS.open(ruta, "r");
    if (!f) return false;
    const bool ok = f.size() == longitud && f.read(datos, longitud) == longitud;
    f.close();
    return ok;
}

bool BufferLittleFS::AlmacenLittleFS::escribirMeta(const char* nombre, const uint8_t* datos,
                                                   size_t longitud) {
    File f = LittleFS.open(rutaMeta(nombre), "w");
    if (!f) return false;
    const bool ok = f.write(datos, longitud) == longitud;
    f.close();
    return ok;
}

size_t BufferLittleFS::AlmacenLittleFS::tamanoCuarentena() {
    if (!LittleFS.exists(RUTA_CUARENTENA)) return 0;
    File f = LittleFS.open(RUTA_CUARENTENA, "r");
    if (!f) return 0;
    const size_t t = f.size();
    f.close();
    return t;
}

size_t BufferLittleFS::AlmacenLittleFS::anexarCuarentena(const uint8_t* datos, size_t longitud) {
    File f = LittleFS.open(RUTA_CUARENTENA, "a");
    if (!f) return 0;
    const size_t escritos = f.write(datos, longitud);
    f.close();
    return escritos;
}

bool BufferLittleFS::AlmacenLittleFS::leerCuarentena(size_t desplazamiento, uint8_t* datos, size_t longitud) {
    File f = LittleFS.open(RUTA_CUARENTENA, "r");
    if (!f) return false;
    const bool ok = f.seek(desplazamiento) && f.read(datos, longitud) == longitud;
    f.close();
    return ok;
}

size_t BufferLittleFS::AlmacenLittleFS::bytesLibres() {
    const size_t total = LittleFS.totalBytes();
    const size_t usados = LittleFS.usedBytes();
    return total > usados ? total - usados : 0;
}

// =========================================================================
// Contador persistente de pérdidas (NVS)
// =========================================================================

static void ponerU32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}
static uint32_t leerU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Formato y política de las dos claves (PER1 intacta + `cuar_desc`, por el
// rollback OTA): core::PerdidasEnClaves. Aquí solo el acceso a NVS.
size_t BufferLittleFS::ClavesNVS::leer(const char* clave, uint8_t* datos, size_t maximo) {
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, true)) return 0;
    const size_t n = nvs.isKey(clave) ? nvs.getBytes(clave, datos, maximo) : 0;
    nvs.end();
    return n;
}

bool BufferLittleFS::ClavesNVS::escribir(const char* clave, const uint8_t* datos, size_t longitud) {
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, false)) return false;
    const bool ok = nvs.putBytes(clave, datos, longitud) == longitud;
    nvs.end();
    return ok;
}

// =========================================================================
// BufferLittleFS
// =========================================================================

// =========================================================================
// Sello de hora del primer envío (HU-11 esc. 2)
// =========================================================================

bool BufferLittleFS::SelloLittleFS::cargar(uint8_t datos[core::TAM_SELLO_ENVIO]) {
    xSemaphoreTakeRecursive(_m, portMAX_DELAY);
    const bool ok = _almacen.leerMeta("sello", datos, core::TAM_SELLO_ENVIO);
    xSemaphoreGiveRecursive(_m);
    return ok;
}

bool BufferLittleFS::SelloLittleFS::guardar(const uint8_t datos[core::TAM_SELLO_ENVIO]) {
    xSemaphoreTakeRecursive(_m, portMAX_DELAY);
    const bool ok = _almacen.escribirMeta("sello", datos, core::TAM_SELLO_ENVIO);
    xSemaphoreGiveRecursive(_m);
    return ok;
}

BufferLittleFS::BufferLittleFS()
    : _mutex(xSemaphoreCreateRecursiveMutex()),
      _cerrojo(_mutex),
      _perdidas(_clavesNvs),
      _sello(_mutex, _almacen),
      _cola(_almacen, _perdidas, configCola()) {}

// =========================================================================
// Montaje con reintentos y evidencia (HU-06 esc. 2)
// =========================================================================

bool BufferLittleFS::LittleFSMontaje::hayParticion() {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                    LITTLEFS_ETIQUETA_PARTICION) != nullptr;
}

bool BufferLittleFS::LittleFSMontaje::montar() {
    return LittleFS.begin(false, "/littlefs", 10, LITTLEFS_ETIQUETA_PARTICION);
}

bool BufferLittleFS::LittleFSMontaje::formatearYMontar() {
    return LittleFS.begin(true, "/littlefs", 10, LITTLEFS_ETIQUETA_PARTICION);
}

// HU-06 esc. 2: lectura en crudo para el volcado previo al formateo. Con Flash
// Encryption (`produccion`) esp_partition_read descifra una partición cifrada.
size_t BufferLittleFS::LittleFSMontaje::bytesParticion() {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                        LITTLEFS_ETIQUETA_PARTICION);
    return p == nullptr ? 0 : p->size;
}

bool BufferLittleFS::LittleFSMontaje::leerCrudo(size_t desplazamiento, uint8_t* datos, size_t longitud) {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                        LITTLEFS_ETIQUETA_PARTICION);
    if (p == nullptr || desplazamiento + longitud > p->size) return false;
    return esp_partition_read(p, desplazamiento, datos, longitud) == ESP_OK;
}

// "fs_volcado" (532 B, ver core::codificarVolcadoMontaje): se sobrescribe con
// el último fallo de montaje. NVS va cifrado en `produccion`.
bool BufferLittleFS::EvidenciaMontajeNVS::guardarVolcado(const uint8_t datos[core::TAM_VOLCADO_MONTAJE]) {
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, false)) return false;
    const bool ok = nvs.putBytes("fs_volcado", datos, core::TAM_VOLCADO_MONTAJE) == core::TAM_VOLCADO_MONTAJE;
    nvs.end();
    return ok;
}

bool BufferLittleFS::leerVolcadoMontaje(uint8_t datos[core::TAM_VOLCADO_MONTAJE]) {
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, true)) return false;
    const size_t n = nvs.getBytes("fs_volcado", datos, core::TAM_VOLCADO_MONTAJE);
    nvs.end();
    return n == core::TAM_VOLCADO_MONTAJE;
}

// "fs_montaje" (28 B): 'F''S''M''1', 5 contadores y CRC32 de los bytes 0..23.
bool BufferLittleFS::EvidenciaMontajeNVS::cargar(core::EvidenciaMontaje& e) {
    uint8_t b[28];
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, true)) return false;
    const size_t n = nvs.getBytes("fs_montaje", b, sizeof(b));
    nvs.end();
    if (n != sizeof(b) || b[0] != 'F' || b[1] != 'S' || b[2] != 'M' || b[3] != '1') return false;
    if (core::crc32(b, 24) != leerU32(&b[24])) return false;
    e.formateos = leerU32(&b[4]);
    e.ultimoFormateoBoot = leerU32(&b[8]);
    e.montajesConReintento = leerU32(&b[12]);
    e.montajesFallidos = leerU32(&b[16]);
    e.fallosUltimoEpisodio = leerU32(&b[20]);
    return true;
}

bool BufferLittleFS::EvidenciaMontajeNVS::guardar(const core::EvidenciaMontaje& e) {
    uint8_t b[28];
    b[0] = 'F'; b[1] = 'S'; b[2] = 'M'; b[3] = '1';
    ponerU32(&b[4], e.formateos);
    ponerU32(&b[8], e.ultimoFormateoBoot);
    ponerU32(&b[12], e.montajesConReintento);
    ponerU32(&b[16], e.montajesFallidos);
    ponerU32(&b[20], e.fallosUltimoEpisodio);
    ponerU32(&b[24], core::crc32(b, 24));
    Preferences nvs;
    if (!nvs.begin(NVS_NAMESPACE, false)) return false;
    const bool ok = nvs.putBytes("fs_montaje", b, sizeof(b)) == sizeof(b);
    nvs.end();
    return ok;
}

bool BufferLittleFS::begin(bool& formateado, core::InformeMontaje& informe, uint32_t bootId) {
    formateado = false;
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);

    LittleFSMontaje fs;
    EvidenciaMontajeNVS evidencia;
    core::PoliticaMontaje politica;
    politica.intentos = BUFFER_INTENTOS_MONTAJE;
    politica.esperaMs = BUFFER_ESPERA_MONTAJE_MS;
    politica.formatearSiNoMonta = BUFFER_FORMATEAR_SI_NO_MONTA != 0;
    politica.maxRescate = BUFFER_MAX_RESCATE_CRUDO;
    _informeFS = core::montarSistemaArchivos(fs, evidencia, bootId, politica);
    if (_informeFS.intentosFallidos > 0) {
        LOG_E("Buffer", "LittleFS no monto en %lu intento(s): %s (evidencia en NVS: %s, formateos=%lu).",
              (unsigned long)_informeFS.intentosFallidos, core::nombreResultadoMontaje(_informeFS.resultado),
              _informeFS.evidenciaPersistida ? "si" : "NO", (unsigned long)_informeFS.evidencia.formateos);
    }
    if (_informeFS.resultado == core::ResultadoMontaje::Formateado ||
        _informeFS.resultado == core::ResultadoMontaje::Fallido) {
        LOG_E("Buffer", "Volcado de la particion antes de formatear: %s (%lu B; comando 'volcado').",
              _informeFS.volcadoGuardado ? "guardado en NVS" : "NO guardado",
              (unsigned long)_informeFS.volcadoBytes);
    }
    if (_informeFS.resultado != core::ResultadoMontaje::Montado &&
        _informeFS.resultado != core::ResultadoMontaje::Formateado) {
        LOG_E("Buffer", "LittleFS sin montar (%s): no se formatea%s.",
              core::nombreResultadoMontaje(_informeFS.resultado),
              _informeFS.resultado == core::ResultadoMontaje::SinParticion ? " (no hay particion)" : "");
        // HU-06 esc. 3: cada lectura se contará como perdida; el contador
        // sigue el histórico de NVS en vez de reescribirlo desde cero.
        _cola.cargarPerdidas();
        xSemaphoreGiveRecursive(_mutex);
        return false;
    }
    formateado = _informeFS.resultado == core::ResultadoMontaje::Formateado;
    if (!LittleFS.exists(DIR_BASE)) LittleFS.mkdir(DIR_BASE);
    if (!LittleFS.exists(DIR_COLA)) LittleFS.mkdir(DIR_COLA);

    informe = _cola.montar();
    // HU-06 esc. 2: lo rescatado en crudo antes de formatear vuelve a la cola.
    if (formateado) {
        _rescatadosRepuestos = (uint32_t)core::reponerRescatados(_cola, _informeFS.rescatados);
        LOG_E("Buffer", "Rescate en crudo antes de formatear: %lu valido(s) repuesto(s) de %lu, %lu con CRC "
                        "invalido, %lu fuera de tope%s.",
              (unsigned long)_rescatadosRepuestos, (unsigned long)_informeFS.rescatados.size(),
              (unsigned long)_informeFS.rescateCorruptos, (unsigned long)_informeFS.rescateFueraDeTope,
              _informeFS.rescateCompleto ? "" : " (lectura incompleta)");
        informe.pendientes = _cola.pendientes();
    }
    _informeFS.rescatadosHallados = (uint32_t)_informeFS.rescatados.size();
    std::vector<core::RegistroLectura>().swap(_informeFS.rescatados);  // libera la RAM
    xSemaphoreGiveRecursive(_mutex);

    LOG_I("Buffer", "Montado: %lu pendientes en %lu segmentos, %u%% ocupado, %u KB libres.",
          (unsigned long)informe.pendientes, (unsigned long)informe.segmentos,
          (unsigned)ocupacionPct(), (unsigned)(bytesLibres() / 1024));
    if (informe.segmentosConColaParcial > 0) {
        LOG_E("Buffer", "%lu segmento(s) con escritura interrumpida: %lu bytes incompletos ignorados.",
              (unsigned long)informe.segmentosConColaParcial,
              (unsigned long)informe.bytesParcialesIgnorados);
    }
    if (informe.cursorReconstruido) {
        LOG_E("Buffer", "Cursor ilegible: se reenviara desde el inicio (el backend deduplica).");
    }
    // Una tabla de particiones con LittleFS menor que la necesaria satura la
    // cola antes de su capacidad nominal o deja sin sitio a la cuarentena
    // nominal: se avisa en vez de descubrirlo en campo.
    const size_t minimo = core::bytesMinimosParticionConCuarentena(configCola());
    if (bytesTotales() < minimo) {
        LOG_E("Buffer", "LittleFS de %u KB < %u KB necesarios para %lu lecturas y la cuarentena nominal.",
              (unsigned)(bytesTotales() / 1024), (unsigned)(minimo / 1024), (unsigned long)capacidad());
    }
    return true;
}

core::ResultadoGuardado BufferLittleFS::guardar(const core::RegistroLectura& registro) {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    const core::ResultadoGuardado r = _cola.guardar(registro);
    xSemaphoreGiveRecursive(_mutex);
    return r;
}

core::ResultadoGuardado BufferLittleFS::guardarLote(const core::RegistroLectura* registros, size_t n,
                                                    size_t& guardados, core::ContarPerdidas contar) {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    const core::ResultadoGuardado r = _cola.guardarLote(registros, n, guardados, contar);
    xSemaphoreGiveRecursive(_mutex);
    return r;
}

core::ResumenDrenaje BufferLittleFS::drenar(core::Transmisor& transmisor, int maxPorCiclo) {
    return core::drenar(_cola, transmisor, maxPorCiclo, &_cerrojo);
}

uint32_t BufferLittleFS::entradasCuarentenaV1() {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    uint32_t n = 0;
    if (LittleFS.exists(RUTA_CUARENTENA_V1)) {
        File f = LittleFS.open(RUTA_CUARENTENA_V1, "r");
        if (f) {
            n = (uint32_t)(f.size() / core::TAM_ENTRADA_CUARENTENA_V1);
            f.close();
        }
    }
    xSemaphoreGiveRecursive(_mutex);
    return n;
}

uint32_t BufferLittleFS::exportarCuarentena(uint32_t desde, uint32_t n, void (*linea)(const std::string&)) {
    // Índice único: primero las v2, detrás las v1 heredadas y al final los
    // retenidos en su segmento (ADR-02, detalle `retenido_en_cola`). El mutex
    // se toma por entrada: exportar no puede frenar la captura.
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    const uint32_t v2 = _cola.entradasCuarentena();
    xSemaphoreGiveRecursive(_mutex);
    const uint32_t v1 = entradasCuarentenaV1();
    uint32_t exportadas = 0;
    for (uint32_t i = desde; exportadas < n; ++i) {
        if (i >= v2 + v1) {
            uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
            xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
            const bool ok = _cola.leerRetenido(i - v2 - v1, entrada);
            xSemaphoreGiveRecursive(_mutex);
            if (!ok) break;
            linea(core::exportarEntradaCuarentena(i, entrada, sizeof(entrada)));
        } else if (i < v2) {
            uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
            xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
            const bool ok = _cola.leerEntradaCuarentena(i, entrada);
            xSemaphoreGiveRecursive(_mutex);
            if (!ok) break;
            linea(core::exportarEntradaCuarentena(i, entrada, sizeof(entrada)));
        } else {
            // Cuarentena v1 de un firmware previo: solo lectura, nunca se reescribe.
            uint8_t entrada[core::TAM_ENTRADA_CUARENTENA_V1];
            xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
            bool ok = false;
            if (LittleFS.exists(RUTA_CUARENTENA_V1)) {
                File f = LittleFS.open(RUTA_CUARENTENA_V1, "r");
                if (f) {
                    ok = f.seek((size_t)(i - v2) * sizeof(entrada)) &&
                         f.read(entrada, sizeof(entrada)) == sizeof(entrada);
                    f.close();
                }
            }
            xSemaphoreGiveRecursive(_mutex);
            if (!ok) break;
            linea(core::exportarEntradaCuarentena(i, entrada, sizeof(entrada)));
        }
        ++exportadas;
    }
    return exportadas;
}

uint32_t BufferLittleFS::descartarPendientes(void (*entreTandas)()) {
    static constexpr uint32_t SEGMENTOS_POR_TANDA = 10;
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    const uint32_t ultimo = _cola.prepararDescarte();
    xSemaphoreGiveRecursive(_mutex);

    uint32_t total = 0;
    bool quedan = ultimo != 0;
    while (quedan) {
        xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
        total += _cola.descartarTanda(ultimo, SEGMENTOS_POR_TANDA, quedan);
        xSemaphoreGiveRecursive(_mutex);
        if (entreTandas != nullptr) entreTandas();
    }
    return total;
}

void BufferLittleFS::extremosPendientes(core::RegistroLectura& primero, bool& hayPrimero,
                                        core::RegistroLectura& ultimo, bool& hayUltimo) {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    _cola.extremosPendientes(primero, hayPrimero, ultimo, hayUltimo);
    xSemaphoreGiveRecursive(_mutex);
}

#define CON_MUTEX(expr)                                   \
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);       \
    auto _valor = (expr);                                 \
    xSemaphoreGiveRecursive(_mutex);                      \
    return _valor

uint32_t BufferLittleFS::pendientes() { CON_MUTEX(_cola.pendientes()); }
uint8_t BufferLittleFS::ocupacionPct() { CON_MUTEX(_cola.ocupacionPct()); }
uint32_t BufferLittleFS::capacidad() { CON_MUTEX(_cola.capacidadRegistros()); }
uint32_t BufferLittleFS::cuarentenados() { CON_MUTEX(_cola.cuarentenados()); }
uint32_t BufferLittleFS::cuarentenaDesbordada() { CON_MUTEX(_cola.cuarentenaDesbordada()); }
uint32_t BufferLittleFS::entradasCuarentena() { CON_MUTEX(_cola.entradasCuarentena()); }
uint32_t BufferLittleFS::cuarentenaEnDesborde() { CON_MUTEX(_cola.cuarentenaEnDesborde()); }
uint32_t BufferLittleFS::retenidosEnCola() { CON_MUTEX(_cola.retenidosEnCola()); }
uint32_t BufferLittleFS::retenidosDesalojados() { CON_MUTEX(_cola.retenidosDesalojados()); }
uint32_t BufferLittleFS::erroresEscritura() { CON_MUTEX(_cola.erroresEscritura()); }
core::EstadoPerdidas BufferLittleFS::perdidas() { CON_MUTEX(_cola.perdidas()); }
size_t BufferLittleFS::bytesLibres() { CON_MUTEX(_almacen.bytesLibres()); }
size_t BufferLittleFS::bytesTotales() { CON_MUTEX(LittleFS.totalBytes()); }

bool BufferLittleFS::consumirAvisoOcupacion(uint8_t& pct) {
    CON_MUTEX(_cola.consumirAvisoOcupacion(pct));
}
bool BufferLittleFS::consumirAvisoPerdidas(core::EstadoPerdidas& estado) {
    CON_MUTEX(_cola.consumirAvisoPerdidas(estado));
}

#undef CON_MUTEX
