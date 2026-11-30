#include "MontajeBuffer.h"

#include <algorithm>
#include <cstring>

#include "Json.h"
#include "Registro.h"

namespace core {

static void ponerU32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t leerU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void codificarVolcadoMontaje(const VolcadoMontaje& v, uint8_t b[TAM_VOLCADO_MONTAJE]) {
    b[0] = 'V';
    b[1] = 'O';
    b[2] = 'L';
    b[3] = '1';
    ponerU32(&b[4], v.bootId);
    ponerU32(&b[8], v.intentosFallidos);
    ponerU32(&b[12], v.bytesLeidos);
    std::memcpy(&b[16], v.datos, sizeof(v.datos));
    ponerU32(&b[TAM_VOLCADO_MONTAJE - 4], crc32(b, TAM_VOLCADO_MONTAJE - 4));
}

bool decodificarVolcadoMontaje(const uint8_t* b, size_t longitud, VolcadoMontaje& v) {
    v = VolcadoMontaje();
    if (b == nullptr || longitud != TAM_VOLCADO_MONTAJE) return false;
    if (b[0] != 'V' || b[1] != 'O' || b[2] != 'L' || b[3] != '1') return false;
    v.bootId = leerU32(&b[4]);
    v.intentosFallidos = leerU32(&b[8]);
    v.bytesLeidos = leerU32(&b[12]);
    std::memcpy(v.datos, &b[16], sizeof(v.datos));
    return crc32(b, TAM_VOLCADO_MONTAJE - 4) == leerU32(&b[TAM_VOLCADO_MONTAJE - 4]);
}

std::string exportarVolcadoMontaje(const uint8_t* datos, size_t longitud) {
    ObjetoJSON o;
    VolcadoMontaje v;
    const bool integro = decodificarVolcadoMontaje(datos, longitud, v);
    const bool formato = longitud == TAM_VOLCADO_MONTAJE && datos != nullptr && datos[0] == 'V';
    o.booleano("integro", integro);
    if (!formato) {
        o.cadena("error", "sin_volcado");
        return o.cerrar();
    }
    o.sinSigno("boot_id", v.bootId);
    o.sinSigno("intentos_fallidos", v.intentosFallidos);
    o.sinSigno("bytes_leidos", v.bytesLeidos);
    bool marca = false;
    for (size_t i = 0; i + 8 <= sizeof(v.datos) && !marca; ++i) {
        marca = std::memcmp(&v.datos[i], "littlefs", 8) == 0;
    }
    o.booleano("superbloque_littlefs", marca);
    static const char* const HEX = "0123456789abcdef";
    std::string hex;
    hex.reserve(sizeof(v.datos) * 2);
    for (uint8_t c : v.datos) {
        hex += HEX[c >> 4];
        hex += HEX[c & 0x0F];
    }
    o.cadena("datos", hex);
    return o.cerrar();
}

/// Lee el comienzo de los bloques 0 y 1 y lo guarda en NVS. Sin poder leer,
/// el volcado queda igual (con 0 bytes leídos): también es evidencia.
static void volcarParticion(SistemaArchivos& fs, PersistenciaMontaje& persistencia, uint32_t bootId,
                            InformeMontajeFS& inf) {
    VolcadoMontaje v;
    v.bootId = bootId;
    v.intentosFallidos = inf.intentosFallidos;
    for (size_t b = 0; b < VOLCADO_BLOQUES; ++b) {
        uint8_t* destino = &v.datos[b * VOLCADO_BYTES_POR_BLOQUE];
        if (fs.leerCrudo(b * VOLCADO_TAM_BLOQUE_FS, destino, VOLCADO_BYTES_POR_BLOQUE)) {
            v.bytesLeidos += (uint32_t)VOLCADO_BYTES_POR_BLOQUE;
        } else {
            std::memset(destino, 0, VOLCADO_BYTES_POR_BLOQUE);
        }
    }
    uint8_t b[TAM_VOLCADO_MONTAJE];
    codificarVolcadoMontaje(v, b);
    inf.volcadoGuardado = persistencia.guardarVolcado(b);
    inf.volcadoBytes = v.bytesLeidos;
}

/// HU-06 esc. 2: sin montar no hay archivos, pero cada registro lleva su
/// marca y su CRC32. Se recorre la partición en crudo (bloques de 4 KB más el
/// solape de un registro, porque un archivo pequeño vive suelto dentro de los
/// metadatos) y se conservan los `max` válidos más recientes, sin repetir
/// identidad (LittleFS deja copias viejas al copiar en escritura). Lo que
/// falla el CRC es lo único que se descarta, y queda contado.
static void rescatarEnCrudo(SistemaArchivos& fs, uint32_t max, InformeMontajeFS& inf) {
    const size_t total = fs.bytesParticion();
    if (max == 0 || total < TAM_REGISTRO) return;
    auto clave = [](const RegistroLectura& r) { return ((uint64_t)r.bootId << 32) | r.seqNo; };
    auto masReciente = [&](const RegistroLectura& a, const RegistroLectura& b) { return clave(a) > clave(b); };
    auto mismaIdentidad = [&](const RegistroLectura& a, const RegistroLectura& b) { return clave(a) == clave(b); };
    std::vector<RegistroLectura>& v = inf.rescatados;
    v.clear();
    v.reserve((size_t)max + 256);  // sin realojar a mitad del recorrido (pico de RAM acotado)
    // Sin repetidos y como mucho `max`: lo que sobra cuenta como fuera de tope.
    auto compactar = [&]() {
        std::sort(v.begin(), v.end(), masReciente);
        v.erase(std::unique(v.begin(), v.end(), mismaIdentidad), v.end());
        if (v.size() > max) {
            inf.rescateFueraDeTope += (uint32_t)(v.size() - max);
            v.resize(max);
        }
    };
    const size_t paso = VOLCADO_TAM_BLOQUE_FS;
    std::vector<uint8_t> buf(paso + TAM_REGISTRO - 1);
    bool completo = true;
    for (size_t desde = 0; desde < total; desde += paso) {
        const size_t largo = std::min(buf.size(), total - desde);
        if (largo < TAM_REGISTRO) break;
        if (!fs.leerCrudo(desde, buf.data(), largo)) {
            completo = false;
            continue;
        }
        // Solo los que empiezan en este tramo; el solape es para el que cruza el borde.
        const size_t ultimoInicio = std::min(paso, largo - TAM_REGISTRO + 1);
        for (size_t i = 0; i < ultimoInicio; ++i) {
            if (buf[i] != 'T' || buf[i + 1] != 'R' || buf[i + 2] != VERSION_FORMATO_REGISTRO) continue;
            RegistroLectura r;
            if (!decodificarRegistro(&buf[i], r)) {
                inf.rescateCorruptos++;
                continue;
            }
            v.push_back(r);
            if (v.size() >= (size_t)max + 256) compactar();
        }
    }
    compactar();
    std::reverse(v.begin(), v.end());  // orden FIFO: (boot_id, seq_no) ascendente
    inf.rescateCompleto = completo;
}

size_t reponerRescatados(ColaLecturas& cola, const std::vector<RegistroLectura>& rescatados) {
    if (rescatados.empty()) return 0;
    size_t guardados = 0;
    cola.guardarLote(rescatados.data(), rescatados.size(), guardados);
    return guardados;
}

const char* nombreResultadoMontaje(ResultadoMontaje r) {
    switch (r) {
        case ResultadoMontaje::Montado:      return "montado";
        case ResultadoMontaje::Formateado:   return "formateado";
        case ResultadoMontaje::SinParticion: return "sin_particion";
        case ResultadoMontaje::Fallido:
        default:                             return "fallido";
    }
}

InformeMontajeFS montarSistemaArchivos(SistemaArchivos& fs, PersistenciaMontaje& persistencia, uint32_t bootId,
                                       const PoliticaMontaje& politica) {
    InformeMontajeFS inf;
    if (!persistencia.cargar(inf.evidencia)) inf.evidencia = EvidenciaMontaje();

    if (!fs.hayParticion()) {
        inf.resultado = ResultadoMontaje::SinParticion;
        return inf;
    }

    const uint32_t intentos = politica.intentos == 0 ? 1 : politica.intentos;
    for (uint32_t i = 0; i < intentos; ++i) {
        if (i > 0) fs.esperar(politica.esperaMs);
        if (fs.montar()) {
            inf.resultado = ResultadoMontaje::Montado;
            inf.intentosFallidos = i;
            if (i > 0) {
                inf.evidencia.montajesConReintento++;
                inf.evidencia.fallosUltimoEpisodio = i;
                inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
            }
            return inf;
        }
    }
    inf.intentosFallidos = intentos;
    inf.evidencia.fallosUltimoEpisodio = intentos;
    // HU-06 esc. 2: el volcado va ANTES de decidir formatear.
    if (politica.volcarAntesDeFormatear) volcarParticion(fs, persistencia, bootId, inf);

    if (!politica.formatearSiNoMonta) {
        inf.evidencia.montajesFallidos++;
        inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
        inf.resultado = ResultadoMontaje::Fallido;
        return inf;
    }

    // HU-06 esc. 2: los registros válidos se leen en crudo ANTES de formatear.
    rescatarEnCrudo(fs, politica.maxRescate, inf);

    // La evidencia va ANTES de formatear: si el nodo se corta durante el
    // formateo, o el evento `arranque` nunca llega a publicarse, queda en NVS.
    inf.evidencia.formateos++;
    inf.evidencia.ultimoFormateoBoot = bootId;
    inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
    inf.resultado = fs.formatearYMontar() ? ResultadoMontaje::Formateado : ResultadoMontaje::Fallido;
    return inf;
}

}  // namespace core
