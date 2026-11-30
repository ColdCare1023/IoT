#include "ColaLecturas.h"

#include <algorithm>
#include <cstring>

#include "Json.h"

namespace core {

static const char* const META_CURSOR = "cursor";
static const size_t TAM_CURSOR = 20;

// ADR-02: /tt/retenidos.bin, tamaño fijo (reemplazo atómico como el cursor):
//   'R''T''N''2', n (u32),
//   MAX_DESCRIPTORES_RETENIDOS × descriptor de 56 B {motivo, modo de hora,
//     calidad, largo del detalle, desplazamiento u32, detalle 48 B},
//   n × {id u32, códigos de 4 bits 64 B}, relleno con ceros hasta
//   MAX_SEGMENTOS_RETENIDOS entradas, CRC32 de todo lo anterior (≈ 2,7 KB).
static const char* const META_RETENIDOS = "retenidos";
static const size_t TAM_DESCRIPTOR_RETENIDO = 8 + TAM_DETALLE_CUARENTENA;
static const size_t TAM_ENTRADA_RETENIDO = 4 + MAX_REGISTROS_SEGMENTO_RETENIDO / 2;
static const size_t DESP_SEGMENTOS_RETENIDOS = 8 + MAX_DESCRIPTORES_RETENIDOS * TAM_DESCRIPTOR_RETENIDO;
static const size_t TAM_RETENIDOS = DESP_SEGMENTOS_RETENIDOS + MAX_SEGMENTOS_RETENIDOS * TAM_ENTRADA_RETENIDO + 4;
/// Código 4..6: se retuvo con el diccionario lleno; el motivo sí se conserva.
static const char* const DETALLE_RETENIDO_SIN_DETALLE = "retenido_sin_detalle";
static const uint8_t PRIMER_CODIGO_SIN_DETALLE = 4;
static const uint8_t PRIMER_CODIGO_DESCRIPTOR = 7;
static_assert(PRIMER_CODIGO_DESCRIPTOR + MAX_DESCRIPTORES_RETENIDOS <= 16, "códigos de 4 bits");

static void ponerU32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t leerU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static size_t bloquesPara(size_t bytes, size_t tamBloque) {
    if (tamBloque == 0) tamBloque = 1;
    return (bytes + tamBloque - 1) / tamBloque;
}

ColaLecturas::ColaLecturas(AlmacenSegmentos& almacen, PersistenciaPerdidas& perdidas,
                           const ConfigCola& config)
    : _almacen(almacen), _persistencia(perdidas), _config(config) {
    if (_config.registrosPorSegmento == 0) _config.registrosPorSegmento = 1;
    if (_config.maxSegmentos == 0) _config.maxSegmentos = 1;
}

// =========================================================================
// Montaje / recuperación tras reinicio (HU-06 escenario 2)
// =========================================================================

InformeMontaje ColaLecturas::montar() {
    InformeMontaje informe;
    _segmentos.clear();
    _cursorIndice = 0;

    std::vector<uint32_t> ids = _almacen.listarSegmentos();
    std::sort(ids.begin(), ids.end());

    // ── Cursor ───────────────────────────────────────────────────────────
    uint8_t buf[TAM_CURSOR];
    bool cursorOk = _almacen.leerMeta(META_CURSOR, buf, TAM_CURSOR) && buf[0] == 'C' &&
                    buf[1] == 'R' && buf[2] == 'S' && buf[3] == '1' &&
                    crc32(buf, 16) == leerU32(&buf[16]);
    uint32_t cursorSeg = 0, cursorIdx = 0, siguienteGuardado = 1;
    if (cursorOk) {
        cursorSeg = leerU32(&buf[4]);
        cursorIdx = leerU32(&buf[8]);
        siguienteGuardado = leerU32(&buf[12]);
    }

    // ── Retenidos (ADR-02) ───────────────────────────────────────────────
    // Un retenido cuyo segmento ya no existe no tiene nada que conservar.
    _cargarRetenidos();
    bool retenidosCambiaron = false;
    for (size_t k = 0; k < _retenidos.size();) {
        if (!std::binary_search(ids.begin(), ids.end(), _retenidos[k].id)) {
            _retenidos.erase(_retenidos.begin() + (long)k);
            retenidosCambiaron = true;
        } else {
            ++k;
        }
    }

    uint32_t mayorId = 0;
    for (uint32_t id : ids) {
        if (id > mayorId) mayorId = id;
        const size_t tam = _almacen.tamanoSegmento(id);
        const uint32_t registros = (uint32_t)(tam / TAM_REGISTRO);
        const size_t resto = tam % TAM_REGISTRO;

        if (resto != 0) {
            // Escritura interrumpida (corte de energía a mitad de anexar):
            // se ignora solo la cola incompleta y el segmento se sella para
            // que ningún registro nuevo quede desalineado detrás de ella.
            informe.segmentosConColaParcial++;
            informe.bytesParcialesIgnorados += (uint32_t)resto;
        }
        if (registros == 0) {
            // Sin ningún registro completo: no hay nada recuperable.
            _almacen.borrarSegmento(id);
            informe.segmentosVaciosBorrados++;
            if (_buscarRetenido(id) >= 0) {
                _retenidos.erase(_retenidos.begin() + _buscarRetenido(id));
                retenidosCambiaron = true;
            }
            continue;
        }
        // ADR-02: segmento ya consumido que solo sigue en flash por sus
        // retenidos: fuera de la FIFO (no se reenvía) y nunca se borra aquí.
        if (cursorOk && id < cursorSeg && _buscarRetenido(id) >= 0) continue;
        Segmento s;
        s.id = id;
        s.registros = registros;
        s.sellado = (resto != 0) || registros >= _config.registrosPorSegmento;
        _segmentos.push_back(s);
    }
    // Solo el último segmento puede seguir abierto.
    for (size_t i = 0; i + 1 < _segmentos.size(); ++i) _segmentos[i].sellado = true;
    if (retenidosCambiaron) _persistirRetenidos();

    _siguienteId = std::max<uint32_t>(std::max<uint32_t>(siguienteGuardado, mayorId + 1), 1);

    if (!_segmentos.empty()) {
        if (!cursorOk) {
            // Sin cursor fiable se reenvía desde el principio: el backend
            // deduplica por (device_id, boot_id, seq_no). Duplicar es
            // inofensivo; perder no.
            informe.cursorReconstruido = true;
            _cursorIndice = 0;
        } else {
            // Segmentos anteriores al cursor ya tenían acuse de todo: el
            // corte ocurrió entre el acuse y su borrado.
            while (!_segmentos.empty() && _segmentos[0].id < cursorSeg) {
                _almacen.borrarSegmento(_segmentos[0].id);
                _segmentos.erase(_segmentos.begin());
            }
            if (!_segmentos.empty() && _segmentos[0].id == cursorSeg) {
                _cursorIndice = std::min(cursorIdx, _segmentos[0].registros);
            } else {
                _cursorIndice = 0;
            }
        }
        _normalizarCabeza();
    }
    _persistirCursor();

    // ── Pérdidas persistentes ────────────────────────────────────────────
    cargarPerdidas();

    _avisoArmado = true;
    _evaluarUmbral();

    informe.segmentos = (uint32_t)_segmentos.size();
    informe.pendientes = pendientes();
    return informe;
}

void ColaLecturas::cargarPerdidas() {
    if (!_persistencia.cargar(_perdidas)) _perdidas = EstadoPerdidas();
    // Un episodio abierto al reiniciar se vuelve a reportar: puede que el
    // nodo nunca llegara a avisarlo antes del corte.
    if (_perdidas.episodioAbierto) _avisoPerdidasPendiente = true;
}

// =========================================================================
// Escritura (Core de sensores)
// =========================================================================

bool ColaLecturas::_hayEspacioParaSegmentoNuevo() {
    // ADR-02: un segmento retenido fuera de la FIFO sigue ocupando su sitio.
    return _segmentos.size() + _segmentosFueraDeFifo() < _config.maxSegmentos;
}

ResultadoGuardado ColaLecturas::guardar(const RegistroLectura& registro, ContarPerdidas contar) {
    uint8_t buf[TAM_REGISTRO];
    codificarRegistro(registro, buf);

    // ADR-02: un segmento retenido fuera de la FIFO cede su sitio a la lectura
    // nueva justo cuando hace falta (sus retenidos se descartan con evidencia).
    {
        const bool hayColaAbierta = !_segmentos.empty() && !_segmentos.back().sellado &&
                                    _segmentos.back().registros < _config.registrosPorSegmento;
        const size_t tb = _config.tamBloqueFs == 0 ? 1 : _config.tamBloqueFs;
        const size_t bloquesSegmento = bloquesPara((size_t)_config.registrosPorSegmento * TAM_REGISTRO, tb);
        // Un segmento nuevo puede exigir además un par de metadatos de directorio.
        const size_t necesario = _config.reservaBytesLibres + tb * (hayColaAbierta ? 1 : bloquesSegmento + 2);
        while (_segmentosFueraDeFifo() > 0 &&
               (_almacen.bytesLibres() < necesario || (!hayColaAbierta && !_hayEspacioParaSegmentoNuevo()))) {
            if (!_desalojarRetenido()) break;
        }
    }

    // Margen del sistema de archivos: sin él LittleFS no puede ni hacer el
    // copy-on-write del último bloque ni actualizar el cursor.
    if (_almacen.bytesLibres() < _config.reservaBytesLibres) {
        if (contar == ContarPerdidas::Si) _registrarPerdida(registro);
        return ResultadoGuardado::SaturadoNoAlmacenado;
    }

    const bool hayCola = !_segmentos.empty() && !_segmentos.back().sellado &&
                         _segmentos.back().registros < _config.registrosPorSegmento;
    bool nuevo = false;
    if (!hayCola) {
        if (!_hayEspacioParaSegmentoNuevo()) {
            // 100 %: se preservan las lecturas antiguas; la nueva no entra.
            if (contar == ContarPerdidas::Si) _registrarPerdida(registro);
            return ResultadoGuardado::SaturadoNoAlmacenado;
        }
        Segmento s;
        s.id = _siguienteId++;
        s.registros = 0;
        s.sellado = false;
        _segmentos.push_back(s);
        nuevo = true;
    }

    Segmento& cola = _segmentos.back();
    const size_t escritos = _almacen.anexar(cola.id, buf, TAM_REGISTRO);
    if (escritos != TAM_REGISTRO) {
        _erroresEscritura++;
        if (nuevo && escritos == 0) {
            _almacen.borrarSegmento(cola.id);
            _segmentos.pop_back();
        } else {
            cola.sellado = true;  // cola desalineada: nada más se escribe aquí
        }
        if (contar == ContarPerdidas::Si) _registrarPerdida(registro);
        return ResultadoGuardado::ErrorEscritura;
    }

    cola.registros++;
    if (cola.registros >= _config.registrosPorSegmento) cola.sellado = true;

    _cerrarEpisodioSiAbierto();
    _evaluarUmbral();
    return ResultadoGuardado::Guardado;
}

ResultadoGuardado ColaLecturas::guardarLote(const RegistroLectura* registros, size_t n, size_t& guardados,
                                            ContarPerdidas contar) {
    guardados = 0;
    while (guardados < n) {
        const bool hayCola = !_segmentos.empty() && !_segmentos.back().sellado &&
                             _segmentos.back().registros < _config.registrosPorSegmento;
        // Sin margen libre o sin segmento abierto con hueco: el camino de un
        // registro decide (abre segmento, satura o cuenta la pérdida).
        if (!hayCola || _almacen.bytesLibres() < _config.reservaBytesLibres) {
            const ResultadoGuardado r = guardar(registros[guardados], contar);
            if (r != ResultadoGuardado::Guardado) return r;
            ++guardados;
            continue;
        }
        Segmento& cola = _segmentos.back();
        size_t k = _config.registrosPorSegmento - cola.registros;
        if (k > n - guardados) k = n - guardados;
        std::vector<uint8_t> buf(k * TAM_REGISTRO);
        for (size_t i = 0; i < k; ++i) codificarRegistro(registros[guardados + i], &buf[i * TAM_REGISTRO]);
        const size_t escritos = _almacen.anexar(cola.id, buf.data(), buf.size());
        if (escritos != buf.size()) {
            _erroresEscritura++;
            const size_t completos = escritos / TAM_REGISTRO;
            cola.registros += (uint32_t)completos;
            guardados += completos;
            cola.sellado = true;  // cola desalineada: nada más se escribe aquí
            if (contar == ContarPerdidas::Si) _registrarPerdida(registros[guardados]);
            return ResultadoGuardado::ErrorEscritura;
        }
        cola.registros += (uint32_t)k;
        guardados += k;
        if (cola.registros >= _config.registrosPorSegmento) cola.sellado = true;
        _cerrarEpisodioSiAbierto();
        _evaluarUmbral();
    }
    return ResultadoGuardado::Guardado;
}

void ColaLecturas::_registrarPerdida(const RegistroLectura& r) {
    const uint32_t epoch = r.tiene(BANDERA_TIEMPO_SNTP) ? r.capturadoEpoch : 0;
    _perdidas.total++;
    if (!_perdidas.episodioAbierto) {
        _perdidas.episodioAbierto = true;
        _perdidas.episodio = 0;
        _perdidas.desdeBoot = r.bootId;
        _perdidas.desdeSeq = r.seqNo;
        _perdidas.desdeEpoch = epoch;
    }
    _perdidas.episodio++;
    _perdidas.hastaBoot = r.bootId;
    _perdidas.hastaSeq = r.seqNo;
    _perdidas.hastaEpoch = epoch;
    _persistencia.guardar(_perdidas);
    _avisoPerdidasPendiente = true;
}

void ColaLecturas::_cerrarEpisodioSiAbierto() {
    if (!_perdidas.episodioAbierto) return;
    _perdidas.episodioAbierto = false;
    _persistencia.guardar(_perdidas);
    _avisoPerdidasPendiente = true;  // se reporta el cierre con el periodo final
}

// =========================================================================
// Lectura y liberación (Core de red)
// =========================================================================

void ColaLecturas::_normalizarCabeza() {
    while (!_segmentos.empty()) {
        const Segmento& cabeza = _segmentos[0];
        if (!(cabeza.sellado && _cursorIndice >= cabeza.registros)) break;
        // ADR-02: con retenidos sale de la FIFO pero se queda en flash.
        if (_buscarRetenido(cabeza.id) < 0) _almacen.borrarSegmento(cabeza.id);
        _segmentos.erase(_segmentos.begin());
        _cursorIndice = 0;
    }
}

EstadoCabeza ColaLecturas::leerCabeza(RegistroLectura& registro, uint8_t bruto[TAM_REGISTRO]) {
    _normalizarCabeza();
    if (_segmentos.empty()) return EstadoCabeza::Vacia;
    const Segmento& cabeza = _segmentos[0];
    if (_cursorIndice >= cabeza.registros) return EstadoCabeza::Vacia;

    const size_t desplazamiento = (size_t)_cursorIndice * TAM_REGISTRO;
    bool leido = _almacen.leer(cabeza.id, desplazamiento, bruto, TAM_REGISTRO);
    if (!leido) leido = _almacen.leer(cabeza.id, desplazamiento, bruto, TAM_REGISTRO);  // un reintento
    if (!leido) {
        std::memset(bruto, 0, TAM_REGISTRO);
        return EstadoCabeza::Corrupta;
    }
    return decodificarRegistro(bruto, registro) ? EstadoCabeza::Ok : EstadoCabeza::Corrupta;
}

void ColaLecturas::_avanzarCursor() {
    _cursorIndice++;
    _normalizarCabeza();
    _evaluarUmbral();
}

bool ColaLecturas::confirmarCabeza() {
    if (_segmentos.empty() || _cursorIndice >= _segmentos[0].registros) return false;
    _liberarRetenidoCabeza();  // reenviado tras reconstruir el cursor y ahora con acuse
    _avanzarCursor();
    return _persistirCursor();
}

bool ColaLecturas::cuarentenaLlena() {
    return entradasCuarentena() >= _config.maxRegistrosCuarentena;
}

uint32_t ColaLecturas::entradasCuarentena() {
    return (uint32_t)(_almacen.tamanoCuarentena() / TAM_ENTRADA_CUARENTENA);
}

uint32_t ColaLecturas::cuarentenaEnDesborde() {
    const uint32_t n = entradasCuarentena();
    return n > _config.maxRegistrosCuarentena ? n - _config.maxRegistrosCuarentena : 0;
}

size_t ColaLecturas::bytesComprometidosCola() const {
    // Bloques que la cola todavía va a ocupar hasta su capacidad nominal: los
    // segmentos que faltan, lo que le queda por crecer al segmento abierto y
    // los metadatos de directorio de esos segmentos. LittleFS suelta los pares
    // de metadatos al borrar archivos y los vuelve a pedir al crearlos; se
    // reserva la parte de `BLOQUES_METADATOS_LITTLEFS` (el mismo presupuesto
    // que `bytesMinimosParticion`) proporcional a los segmentos que faltan.
    const size_t tb = _config.tamBloqueFs == 0 ? 1 : _config.tamBloqueFs;
    const size_t bloquesSegmento = bloquesPara((size_t)_config.registrosPorSegmento * TAM_REGISTRO, tb);
    // Los segmentos retenidos (ADR-02) no cuentan: se desalojan cuando la cola
    // necesita su sitio (`_desalojarRetenido`).
    const size_t faltan =
        _segmentos.size() < _config.maxSegmentos ? _config.maxSegmentos - _segmentos.size() : 0;
    size_t bloques = faltan * bloquesSegmento;
    if (_config.maxSegmentos > 0) {
        bloques += bloquesPara(faltan * BLOQUES_METADATOS_LITTLEFS, _config.maxSegmentos);
    }
    if (!_segmentos.empty() && !_segmentos.back().sellado) {
        const size_t usados = bloquesPara((size_t)_segmentos.back().registros * TAM_REGISTRO, tb);
        if (bloquesSegmento > usados) bloques += bloquesSegmento - usados;
    }
    return bloques * tb;
}

bool ColaLecturas::_alinearCuarentena() {
    const size_t resto = _almacen.tamanoCuarentena() % TAM_ENTRADA_CUARENTENA;
    if (resto == 0) return true;
    uint8_t ceros[TAM_ENTRADA_CUARENTENA] = {0};
    _almacen.anexarCuarentena(ceros, TAM_ENTRADA_CUARENTENA - resto);
    return _almacen.tamanoCuarentena() % TAM_ENTRADA_CUARENTENA == 0;
}

bool ColaLecturas::_hayEspacioParaDesborde() {
    // Una entrada nueva puede exigir un bloque entero (el archivo crece por bloques).
    const size_t tb = _config.tamBloqueFs == 0 ? 1 : _config.tamBloqueFs;
    const size_t entrada = std::max(tb, TAM_ENTRADA_CUARENTENA);
    return _almacen.bytesLibres() >= _config.reservaBytesLibres + bytesComprometidosCola() + entrada;
}

bool ColaLecturas::leerEntradaCuarentena(uint32_t indice, uint8_t entrada[TAM_ENTRADA_CUARENTENA]) {
    if (indice >= entradasCuarentena()) return false;
    return _almacen.leerCuarentena((size_t)indice * TAM_ENTRADA_CUARENTENA, entrada, TAM_ENTRADA_CUARENTENA);
}

bool ColaLecturas::cuarentenarCabeza(MotivoCuarentena motivo, const uint8_t bruto[TAM_REGISTRO],
                                     const std::string& detalle, const SelloTiempo* sello) {
    if (_segmentos.empty() || _cursorIndice >= _segmentos[0].registros) return false;

    uint8_t entrada[TAM_ENTRADA_CUARENTENA];
    codificarEntradaCuarentena(motivo, bruto, detalle, entrada, sello);

    // HU-07 esc. 1: nominal → desborde → (sin espacio) descarte con evidencia.
    // El desborde no tiene tope de entradas: lo limita el espacio físico real
    // que sobra tras la reserva libre (COW de LittleFS, cursor) y los bloques
    // que la cola necesita para llegar a su capacidad nominal. Los rechazados
    // no le quitan sitio a las lecturas nuevas (HU-06).
    // Sin poder realinear, escribir dejaría esta y todas las siguientes ilegibles.
    const bool alineada = _alinearCuarentena();
    const bool hayLugar =
        alineada && (entradasCuarentena() < _config.maxRegistrosCuarentena || _hayEspacioParaDesborde());
    size_t escritos = 0;
    if (hayLugar) escritos = _almacen.anexarCuarentena(entrada, TAM_ENTRADA_CUARENTENA);
    if (escritos == TAM_ENTRADA_CUARENTENA) {
        _cuarentenados++;
        _liberarRetenidoCabeza();
    } else {
        // Escritura parcial: se completa con ceros para que las siguientes no
        // queden desalineadas; esta queda con CRC inválido (se exporta como dañada).
        if (escritos > 0) _alinearCuarentena();
        // ADR-02 (decisión provisional): sin sitio se retiene en su segmento,
        // anotado ANTES de mover el cursor; ni se borra ni bloquea la FIFO.
        if (_retenerCabeza(motivo, detalle, sello, bruto)) {
            _avanzarCursor();
            return _persistirCursor();
        }
        // Tope de retenidos o `retenerSinEspacio = false`: no se bloquea la
        // FIFO; queda evidencia persistente (fuera de LittleFS) con la
        // identidad leída de los bytes del registro.
        _perdidas.cuarentenaDescartados++;
        _perdidas.descarteBoot = leerU32(&bruto[4]);
        _perdidas.descarteSeq = leerU32(&bruto[8]);
        _perdidas.descarteMotivo = (uint8_t)motivo;
        _perdidas.descarteDesdeBoot = _perdidas.descarteBoot;
        _perdidas.descarteDesdeSeq = _perdidas.descarteSeq;
        _perdidas.descarteLote = 1;
        _persistencia.guardar(_perdidas);
    }
    _avanzarCursor();
    return _persistirCursor();
}

// =========================================================================
// Retenidos en su segmento (HU-07 esc. 1 / ADR-02)
// =========================================================================

bool ColaLecturas::SegmentoRetenido::vacio() const {
    for (uint8_t b : codigos) {
        if (b != 0) return false;
    }
    return true;
}

void ColaLecturas::SegmentoRetenido::poner(uint32_t i, uint8_t c) {
    const uint32_t desp = 4 * (i % 2);
    codigos[i / 2] = (uint8_t)((codigos[i / 2] & ~(0xFU << desp)) | (((uint32_t)c & 0xFU) << desp));
}

MotivoCuarentena ColaLecturas::_motivoDeCodigo(uint8_t codigo, const DescriptorRetenido* descriptores) {
    if (codigo >= PRIMER_CODIGO_DESCRIPTOR) {
        return (MotivoCuarentena)descriptores[codigo - PRIMER_CODIGO_DESCRIPTOR].motivo;
    }
    if (codigo >= PRIMER_CODIGO_SIN_DETALLE) return (MotivoCuarentena)(codigo - PRIMER_CODIGO_SIN_DETALLE + 1);
    return (MotivoCuarentena)codigo;
}

bool ColaLecturas::_descriptorReferenciado(uint32_t indice) const {
    const uint8_t c = (uint8_t)(PRIMER_CODIGO_DESCRIPTOR + indice);
    for (const auto& r : _retenidos) {
        for (uint32_t pos = 0; pos < MAX_REGISTROS_SEGMENTO_RETENIDO; ++pos) {
            if (r.codigo(pos) == c) return true;
        }
    }
    return false;
}

uint8_t ColaLecturas::_codigoRetenido(MotivoCuarentena motivo, const std::string& detalle,
                                      const SelloTiempo* sello, const uint8_t bruto[TAM_REGISTRO]) {
    const uint8_t m = (uint8_t)((uint8_t)motivo & 0x3U);
    if (m == 0) return 0;
    DescriptorRetenido d;
    d.motivo = m;
    d.detalle = detalle.substr(0, TAM_DETALLE_CUARENTENA);
    if (sello != nullptr) {
        d.calidad = (uint8_t)sello->calidad;
        if (sello->epoch == leerU32(&bruto[12])) {
            d.modoSello = 1;  // la época del propio registro (lectura con SNTP)
        } else {
            // Retrofechada: constante dentro de un arranque, se comparte entre lecturas.
            d.modoSello = 2;
            d.desplazamiento = sello->epoch - leerU32(&bruto[16]);
        }
    }
    if (d.modoSello == 0 && d.detalle.empty()) return m;
    int libre = -1;
    for (uint32_t k = 0; k < MAX_DESCRIPTORES_RETENIDOS; ++k) {
        if (_descriptores[k].motivo != 0 && _descriptores[k] == d) return (uint8_t)(PRIMER_CODIGO_DESCRIPTOR + k);
    }
    for (uint32_t k = 0; k < MAX_DESCRIPTORES_RETENIDOS && libre < 0; ++k) {
        if (_descriptores[k].motivo == 0 || !_descriptorReferenciado(k)) libre = (int)k;
    }
    if (libre < 0) return (uint8_t)(PRIMER_CODIGO_SIN_DETALLE + m - 1);
    _descriptores[libre] = d;
    return (uint8_t)(PRIMER_CODIGO_DESCRIPTOR + libre);
}

void ColaLecturas::_entradaRetenido(uint8_t codigo, const uint8_t bruto[TAM_REGISTRO],
                                    uint8_t entrada[TAM_ENTRADA_CUARENTENA]) const {
    const MotivoCuarentena motivo = _motivoDeCodigo(codigo, _descriptores);
    if (codigo < PRIMER_CODIGO_SIN_DETALLE) {
        codificarEntradaCuarentena(motivo, bruto, std::string(), entrada);
        return;
    }
    if (codigo < PRIMER_CODIGO_DESCRIPTOR) {
        codificarEntradaCuarentena(motivo, bruto, DETALLE_RETENIDO_SIN_DETALLE, entrada);
        return;
    }
    const DescriptorRetenido& d = _descriptores[codigo - PRIMER_CODIGO_DESCRIPTOR];
    if (d.modoSello == 0) {
        codificarEntradaCuarentena(motivo, bruto, d.detalle, entrada);
        return;
    }
    SelloTiempo sello;
    sello.calidad = (CalidadTiempo)d.calidad;
    sello.epoch = d.modoSello == 1 ? leerU32(&bruto[12]) : leerU32(&bruto[16]) + d.desplazamiento;
    codificarEntradaCuarentena(motivo, bruto, d.detalle, entrada, &sello);
}

int ColaLecturas::_buscarRetenido(uint32_t id) const {
    for (size_t k = 0; k < _retenidos.size(); ++k) {
        if (_retenidos[k].id == id) return (int)k;
    }
    return -1;
}

bool ColaLecturas::_estaEnFifo(uint32_t id) const {
    for (const auto& s : _segmentos) {
        if (s.id == id) return true;
    }
    return false;
}

uint32_t ColaLecturas::_segmentosFueraDeFifo() const {
    uint32_t n = 0;
    for (const auto& r : _retenidos) {
        if (!_estaEnFifo(r.id)) n++;
    }
    return n;
}

uint32_t ColaLecturas::retenidosEnCola() const {
    uint32_t n = 0;
    for (const auto& r : _retenidos) {
        for (uint32_t pos = 0; pos < MAX_REGISTROS_SEGMENTO_RETENIDO; ++pos) {
            if (r.tiene(pos)) n++;
        }
    }
    return n;
}

void ColaLecturas::_cargarRetenidos() {
    _retenidos.clear();
    for (auto& d : _descriptores) d = DescriptorRetenido();
    std::vector<uint8_t> buf(TAM_RETENIDOS);
    if (!_almacen.leerMeta(META_RETENIDOS, buf.data(), buf.size())) return;
    if (buf[0] != 'R' || buf[1] != 'T' || buf[2] != 'N' || buf[3] != '2') return;
    if (crc32(buf.data(), TAM_RETENIDOS - 4) != leerU32(&buf[TAM_RETENIDOS - 4])) return;
    for (uint32_t k = 0; k < MAX_DESCRIPTORES_RETENIDOS; ++k) {
        const uint8_t* e = &buf[8 + k * TAM_DESCRIPTOR_RETENIDO];
        DescriptorRetenido d;
        d.motivo = e[0];
        d.modoSello = e[1];
        d.calidad = e[2];
        d.desplazamiento = leerU32(e + 4);
        const size_t largo = std::min<size_t>(e[3], TAM_DETALLE_CUARENTENA);
        d.detalle.assign((const char*)(e + 8), largo);
        _descriptores[k] = d;
    }
    const uint32_t n = std::min<uint32_t>(leerU32(&buf[4]), MAX_SEGMENTOS_RETENIDOS);
    for (uint32_t k = 0; k < n; ++k) {
        const uint8_t* e = &buf[DESP_SEGMENTOS_RETENIDOS + k * TAM_ENTRADA_RETENIDO];
        SegmentoRetenido r;
        r.id = leerU32(e);
        std::memcpy(r.codigos, e + 4, sizeof(r.codigos));
        if (!r.vacio()) _retenidos.push_back(r);
    }
    std::sort(_retenidos.begin(), _retenidos.end(),
              [](const SegmentoRetenido& a, const SegmentoRetenido& b) { return a.id < b.id; });
}

bool ColaLecturas::_persistirRetenidos() {
    std::vector<uint8_t> buf(TAM_RETENIDOS, 0);
    buf[0] = 'R';
    buf[1] = 'T';
    buf[2] = 'N';
    buf[3] = '2';
    const uint32_t n = (uint32_t)std::min<size_t>(_retenidos.size(), MAX_SEGMENTOS_RETENIDOS);
    ponerU32(&buf[4], n);
    for (uint32_t k = 0; k < MAX_DESCRIPTORES_RETENIDOS; ++k) {
        // Una entrada sin referencias se escribe en cero: no deja rastro de más.
        if (_descriptores[k].motivo == 0 || !_descriptorReferenciado(k)) continue;
        const DescriptorRetenido& d = _descriptores[k];
        uint8_t* e = &buf[8 + k * TAM_DESCRIPTOR_RETENIDO];
        e[0] = d.motivo;
        e[1] = d.modoSello;
        e[2] = d.calidad;
        e[3] = (uint8_t)std::min<size_t>(d.detalle.size(), TAM_DETALLE_CUARENTENA);
        ponerU32(e + 4, d.desplazamiento);
        std::memcpy(e + 8, d.detalle.data(), e[3]);
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint8_t* e = &buf[DESP_SEGMENTOS_RETENIDOS + k * TAM_ENTRADA_RETENIDO];
        ponerU32(e, _retenidos[k].id);
        std::memcpy(e + 4, _retenidos[k].codigos, sizeof(_retenidos[k].codigos));
    }
    ponerU32(&buf[TAM_RETENIDOS - 4], crc32(buf.data(), TAM_RETENIDOS - 4));
    return _almacen.escribirMeta(META_RETENIDOS, buf.data(), buf.size());
}

bool ColaLecturas::_retenerCabeza(MotivoCuarentena motivo, const std::string& detalle,
                                  const SelloTiempo* sello, const uint8_t bruto[TAM_REGISTRO]) {
    if (!_config.retenerSinEspacio || _segmentos.empty()) return false;
    if (_config.registrosPorSegmento > MAX_REGISTROS_SEGMENTO_RETENIDO) return false;
    const uint32_t id = _segmentos[0].id;
    int k = _buscarRetenido(id);
    const bool nuevo = k < 0;
    SegmentoRetenido antes;
    DescriptorRetenido descriptoresAntes[MAX_DESCRIPTORES_RETENIDOS];
    for (uint32_t d = 0; d < MAX_DESCRIPTORES_RETENIDOS; ++d) descriptoresAntes[d] = _descriptores[d];
    if (nuevo) {
        const uint32_t tope = std::min<uint32_t>(_config.maxSegmentosRetenidos, MAX_SEGMENTOS_RETENIDOS);
        if (_retenidos.size() >= tope) return false;
        SegmentoRetenido r;
        r.id = id;
        auto pos = std::lower_bound(_retenidos.begin(), _retenidos.end(), id,
                                    [](const SegmentoRetenido& a, uint32_t v) { return a.id < v; });
        k = (int)(pos - _retenidos.begin());
        _retenidos.insert(pos, r);
    } else {
        antes = _retenidos[(size_t)k];
    }
    const uint8_t codigo = _codigoRetenido(motivo, detalle, sello, bruto);
    if (codigo == 0) {
        if (nuevo) _retenidos.erase(_retenidos.begin() + k);
        return false;
    }
    _retenidos[(size_t)k].poner(_cursorIndice, codigo);
    // Sin la anotación persistida, avanzar el cursor podría borrar el segmento
    // en el próximo arranque: se deshace y se cae al descarte con evidencia.
    if (!_persistirRetenidos()) {
        if (nuevo) _retenidos.erase(_retenidos.begin() + k);
        else       _retenidos[(size_t)k] = antes;
        for (uint32_t d = 0; d < MAX_DESCRIPTORES_RETENIDOS; ++d) _descriptores[d] = descriptoresAntes[d];
        return false;
    }
    _retenidosHistorico++;
    return true;
}

void ColaLecturas::_liberarRetenidoCabeza() {
    if (_segmentos.empty()) return;
    const int k = _buscarRetenido(_segmentos[0].id);
    if (k < 0 || !_retenidos[(size_t)k].tiene(_cursorIndice)) return;
    _retenidos[(size_t)k].quitar(_cursorIndice);
    if (_retenidos[(size_t)k].vacio()) _retenidos.erase(_retenidos.begin() + k);
    _persistirRetenidos();
}

bool ColaLecturas::_desalojarRetenido() {
    // El más antiguo de los que ya están fuera de la FIFO.
    for (size_t k = 0; k < _retenidos.size(); ++k) {
        const SegmentoRetenido r = _retenidos[k];
        if (_estaEnFifo(r.id)) continue;
        uint32_t n = 0;
        uint32_t primero = 0;
        uint32_t ultimo = 0;
        for (uint32_t pos = 0; pos < MAX_REGISTROS_SEGMENTO_RETENIDO; ++pos) {
            if (!r.tiene(pos)) continue;
            if (n == 0) primero = pos;
            n++;
            ultimo = pos;
        }
        // Evidencia persistente ANTES de borrar: total y rango (primero, último, cuántos).
        uint8_t brutoPrimero[TAM_REGISTRO] = {0};
        _almacen.leer(r.id, (size_t)primero * TAM_REGISTRO, brutoPrimero, TAM_REGISTRO);
        uint8_t bruto[TAM_REGISTRO] = {0};
        _almacen.leer(r.id, (size_t)ultimo * TAM_REGISTRO, bruto, TAM_REGISTRO);
        _perdidas.cuarentenaDescartados += n;
        _perdidas.descarteDesdeBoot = leerU32(&brutoPrimero[4]);
        _perdidas.descarteDesdeSeq = leerU32(&brutoPrimero[8]);
        _perdidas.descarteLote = n;
        _perdidas.descarteBoot = leerU32(&bruto[4]);
        _perdidas.descarteSeq = leerU32(&bruto[8]);
        _perdidas.descarteMotivo = (uint8_t)_motivoDeCodigo(r.codigo(ultimo), _descriptores);
        _persistencia.guardar(_perdidas);
        _retenidos.erase(_retenidos.begin() + (long)k);
        _persistirRetenidos();
        _almacen.borrarSegmento(r.id);
        _retenidosDesalojados += n;
        return true;
    }
    return false;
}

bool ColaLecturas::leerRetenido(uint32_t indice, uint8_t entrada[TAM_ENTRADA_CUARENTENA]) {
    uint32_t i = 0;
    for (const auto& r : _retenidos) {
        for (uint32_t pos = 0; pos < MAX_REGISTROS_SEGMENTO_RETENIDO; ++pos) {
            if (!r.tiene(pos)) continue;
            if (i++ != indice) continue;
            uint8_t bruto[TAM_REGISTRO];
            if (!_almacen.leer(r.id, (size_t)pos * TAM_REGISTRO, bruto, TAM_REGISTRO)) {
                std::memset(bruto, 0, TAM_REGISTRO);
            }
            _entradaRetenido(r.codigo(pos), bruto, entrada);
            return true;
        }
    }
    return false;
}

uint32_t ColaLecturas::migrarRetenidos(uint32_t max) {
    uint32_t migrados = 0;
    bool cambio = false;
    bool sinSitio = false;
    for (size_t k = 0; k < _retenidos.size() && migrados < max && !sinSitio;) {
        SegmentoRetenido& r = _retenidos[k];
        for (uint32_t pos = 0; pos < MAX_REGISTROS_SEGMENTO_RETENIDO && migrados < max; ++pos) {
            if (!r.tiene(pos)) continue;
            if (!_alinearCuarentena() ||
                !(entradasCuarentena() < _config.maxRegistrosCuarentena || _hayEspacioParaDesborde())) {
                sinSitio = true;
                break;
            }
            uint8_t bruto[TAM_REGISTRO];
            if (!_almacen.leer(r.id, (size_t)pos * TAM_REGISTRO, bruto, TAM_REGISTRO)) {
                std::memset(bruto, 0, TAM_REGISTRO);
            }
            uint8_t entrada[TAM_ENTRADA_CUARENTENA];
            _entradaRetenido(r.codigo(pos), bruto, entrada);
            const size_t escritos = _almacen.anexarCuarentena(entrada, TAM_ENTRADA_CUARENTENA);
            if (escritos != TAM_ENTRADA_CUARENTENA) {
                if (escritos > 0) _alinearCuarentena();
                sinSitio = true;
                break;
            }
            // Primero la copia en cuarentena, luego se quita la marca: un corte
            // entre medias deja un duplicado, nunca una pérdida.
            _cuarentenados++;
            r.quitar(pos);
            cambio = true;
            migrados++;
        }
        if (r.vacio()) {
            const uint32_t id = r.id;
            _retenidos.erase(_retenidos.begin() + (long)k);
            _persistirRetenidos();  // antes de borrar el archivo
            cambio = false;
            if (!_estaEnFifo(id)) _almacen.borrarSegmento(id);
            continue;
        }
        ++k;
    }
    if (cambio) _persistirRetenidos();
    if (migrados > 0) _evaluarUmbral();
    return migrados;
}

uint32_t ColaLecturas::prepararDescarte() {
    if (_segmentos.empty()) return 0;
    _segmentos.back().sellado = true;
    return _segmentos.back().id;
}

uint32_t ColaLecturas::descartarTanda(uint32_t ultimoId, uint32_t maxSegmentos, bool& quedan) {
    uint32_t descartados = 0;
    for (uint32_t borrados = 0; borrados < maxSegmentos; ++borrados) {
        if (_segmentos.empty() || _segmentos[0].id > ultimoId) break;
        const Segmento& cabeza = _segmentos[0];
        if (cabeza.registros > _cursorIndice) descartados += cabeza.registros - _cursorIndice;
        // ADR-02: los retenidos son rechazados, no pendientes; como la
        // cuarentena, no se tocan. El segmento sale de la FIFO y queda en flash.
        if (_buscarRetenido(cabeza.id) < 0) _almacen.borrarSegmento(cabeza.id);
        _segmentos.erase(_segmentos.begin());
        _cursorIndice = 0;
    }
    quedan = !_segmentos.empty() && _segmentos[0].id <= ultimoId;
    _persistirCursor();
    _evaluarUmbral();
    return descartados;
}

bool ColaLecturas::_persistirCursor() {
    uint8_t buf[TAM_CURSOR];
    buf[0] = 'C';
    buf[1] = 'R';
    buf[2] = 'S';
    buf[3] = '1';
    ponerU32(&buf[4], _segmentos.empty() ? _siguienteId : _segmentos[0].id);
    ponerU32(&buf[8], _cursorIndice);
    ponerU32(&buf[12], _siguienteId);
    ponerU32(&buf[16], crc32(buf, 16));
    return _almacen.escribirMeta(META_CURSOR, buf, TAM_CURSOR);
}

// =========================================================================
// Estado y avisos
// =========================================================================

bool ColaLecturas::_leerRegistro(uint32_t idSegmento, uint32_t indice, RegistroLectura& registro) {
    uint8_t bruto[TAM_REGISTRO];
    if (!_almacen.leer(idSegmento, (size_t)indice * TAM_REGISTRO, bruto, TAM_REGISTRO)) return false;
    return decodificarRegistro(bruto, registro);
}

void ColaLecturas::extremosPendientes(RegistroLectura& primero, bool& hayPrimero, RegistroLectura& ultimo,
                                      bool& hayUltimo) {
    hayPrimero = false;
    hayUltimo = false;
    if (pendientes() == 0) return;

    // El más antiguo: el del cursor; si la cabeza ya está consumida (abierta y
    // sin normalizar), el primero del segmento siguiente.
    size_t i = 0;
    uint32_t indice = _cursorIndice;
    while (i < _segmentos.size() && indice >= _segmentos[i].registros) {
        ++i;
        indice = 0;
    }
    if (i < _segmentos.size()) hayPrimero = _leerRegistro(_segmentos[i].id, indice, primero);

    // El más nuevo: el último registro completo del último segmento con datos.
    for (size_t j = _segmentos.size(); j-- > 0;) {
        if (_segmentos[j].registros == 0) continue;
        hayUltimo = _leerRegistro(_segmentos[j].id, _segmentos[j].registros - 1, ultimo);
        break;
    }
}

uint32_t ColaLecturas::pendientes() const {
    uint32_t total = 0;
    for (const auto& s : _segmentos) total += s.registros;
    return total >= _cursorIndice ? total - _cursorIndice : 0;
}

size_t bloquesCuarentenaNominal(const ConfigCola& config, size_t tamBloque) {
    return bloquesPara((size_t)config.maxRegistrosCuarentena * TAM_ENTRADA_CUARENTENA, tamBloque) +
           bloquesPara((size_t)MAX_ENTRADAS_CUARENTENA_V1 * TAM_ENTRADA_CUARENTENA_V1, tamBloque);
}

size_t bytesMinimosParticionConCuarentena(const ConfigCola& config, size_t tamBloque) {
    return bytesMinimosParticion(config, tamBloque) + bloquesCuarentenaNominal(config, tamBloque) * tamBloque;
}

size_t bytesMinimosParticion(const ConfigCola& config, size_t tamBloque) {
    const size_t bytesSegmento = (size_t)config.registrosPorSegmento * TAM_REGISTRO;
    const size_t bloquesPorSegmento = (bytesSegmento + tamBloque - 1) / tamBloque;
    return ((size_t)config.maxSegmentos * bloquesPorSegmento + BLOQUES_METADATOS_LITTLEFS) * tamBloque +
           config.reservaBytesLibres;
}

uint32_t ColaLecturas::capacidadRegistros() const {
    return _config.maxSegmentos * _config.registrosPorSegmento;
}

uint8_t ColaLecturas::ocupacionPct() const {
    // Ocupación FÍSICA: un registro con acuse sigue ocupando su segmento
    // hasta que el segmento entero se libera.
    uint64_t usados = 0;
    for (const auto& s : _segmentos) {
        usados += s.sellado ? _config.registrosPorSegmento : s.registros;
    }
    const uint64_t capacidad = capacidadRegistros();
    if (capacidad == 0) return 100;
    const uint64_t pct = (usados * 100u) / capacidad;
    return (uint8_t)(pct > 100 ? 100 : pct);
}

void ColaLecturas::_evaluarUmbral() {
    const uint8_t pct = ocupacionPct();
    if (_avisoArmado && pct >= _config.umbralAvisoPct) {
        _avisoArmado = false;
        _avisoPendiente = true;
        _pctAviso = pct;
    } else if (!_avisoArmado && pct < _config.umbralRearmePct) {
        _avisoArmado = true;
    }
}

bool ColaLecturas::consumirAvisoOcupacion(uint8_t& pct) {
    if (!_avisoPendiente) return false;
    _avisoPendiente = false;
    pct = _pctAviso;
    return true;
}

bool ColaLecturas::consumirAvisoPerdidas(EstadoPerdidas& estado) {
    if (!_avisoPerdidasPendiente) return false;
    _avisoPerdidasPendiente = false;
    estado = _perdidas;
    return true;
}

// =========================================================================
// Drenaje
// =========================================================================

namespace {
/// RAII: garantiza `soltar()` en todos los caminos de salida.
class Seccion {
public:
    explicit Seccion(Cerrojo* c) : _c(c) { if (_c != nullptr) _c->tomar(); }
    ~Seccion() { if (_c != nullptr) _c->soltar(); }
    Seccion(const Seccion&) = delete;
    Seccion& operator=(const Seccion&) = delete;

private:
    Cerrojo* _c;
};
}  // namespace

ResumenDrenaje drenar(ColaLecturas& cola, Transmisor& transmisor, int maxPorCiclo,
                      Cerrojo* cerrojo) {
    ResumenDrenaje r;
    {
        // ADR-02: si volvió a haber sitio, los retenidos pasan a la cuarentena.
        Seccion s(cerrojo);
        if (cola.segmentosRetenidos() > 0) r.retenidosMigrados = (int)cola.migrarRetenidos(10);
    }
    for (int operaciones = 0; operaciones < maxPorCiclo; ++operaciones) {
        RegistroLectura registro;
        uint8_t bruto[TAM_REGISTRO];
        EstadoCabeza estado;
        // HU-07 esc. 1: nunca detiene; anota si se usó el desborde o se descartó.
        auto cuarentenar = [&](MotivoCuarentena motivo, const std::string& detalle,
                               const SelloTiempo* sello = nullptr) {
            if (cola.cuarentenaLlena()) r.cuarentenaLlena = true;
            const uint32_t antes = cola.cuarentenaDesbordada();
            const uint32_t antesRetenidos = cola.retenidosHistorico();
            cola.cuarentenarCabeza(motivo, bruto, detalle, sello);
            r.descartadosSinEspacio += (int)(cola.cuarentenaDesbordada() - antes);
            r.retenidosSinEspacio += (int)(cola.retenidosHistorico() - antesRetenidos);
        };
        {
            Seccion s(cerrojo);
            estado = cola.leerCabeza(registro, bruto);
            if (estado == EstadoCabeza::Corrupta) {
                cuarentenar(MotivoCuarentena::CrcInvalido, std::string());
                r.corruptos++;
                continue;
            }
        }
        if (estado == EstadoCabeza::Vacia) break;

        // Fuera del cerrojo: aquí se espera el PUBACK y el acuse lógico.
        const ResultadoEnvio resultado = transmisor.enviar(registro);

        Seccion s(cerrojo);
        switch (resultado) {
            case ResultadoEnvio::Confirmado:
                cola.confirmarCabeza();
                r.confirmados++;
                break;
            case ResultadoEnvio::Rechazado: {
                SelloTiempo sello;
                const bool haySello = transmisor.selloPublicado(registro.bootId, registro.seqNo, sello);
                cuarentenar(MotivoCuarentena::RechazadoBackend, transmisor.motivoRechazo(),
                            haySello ? &sello : nullptr);
                r.rechazados++;
                break;
            }
            case ResultadoEnvio::Invalido:
                cuarentenar(MotivoCuarentena::PayloadInvalido, transmisor.motivoRechazo());
                r.invalidos++;
                break;
            case ResultadoEnvio::Fallo:
            case ResultadoEnvio::SinConexion:
            default:
                r.detenido = true;
                return r;
        }
    }
    return r;
}

// =========================================================================
// Entradas de cuarentena (HU-07 esc. 1)
// =========================================================================

const char* nombreMotivoCuarentena(MotivoCuarentena motivo) {
    switch (motivo) {
        case MotivoCuarentena::CrcInvalido:      return "crc_invalido";
        case MotivoCuarentena::PayloadInvalido:  return "payload_invalido";
        case MotivoCuarentena::RechazadoBackend: return "rechazado_backend";
        default:                                 return "desconocido";
    }
}

static bool caracterDetallePermitido(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-' || c == '.' || c == ':';
}

void codificarEntradaCuarentena(MotivoCuarentena motivo, const uint8_t registro[TAM_REGISTRO],
                                const std::string& detalle, uint8_t salida[TAM_ENTRADA_CUARENTENA],
                                const SelloTiempo* sello) {
    uint8_t reg[TAM_REGISTRO];
    std::memcpy(reg, registro, TAM_REGISTRO);  // `registro` puede apuntar dentro de `salida`
    std::memset(salida, 0, TAM_ENTRADA_CUARENTENA);
    salida[0] = (uint8_t)motivo;
    salida[1] = VERSION_ENTRADA_CUARENTENA;
    std::memcpy(&salida[4], reg, TAM_REGISTRO);
    // El detalle viene del backend: se sanea para que la exportación no pueda
    // inyectar nada en la consola ni en el JSON.
    const size_t maxDetalle = sello != nullptr ? TAM_DETALLE_CUARENTENA_CON_SELLO : TAM_DETALLE_CUARENTENA;
    size_t n = 0;
    for (char c : detalle) {
        if (n >= maxDetalle) break;
        salida[44 + n++] = (uint8_t)(caracterDetallePermitido(c) ? c : '_');
    }
    salida[3] = (uint8_t)n;
    if (sello != nullptr) {
        salida[2] = (uint8_t)(1 + (uint8_t)sello->calidad);
        ponerU32(&salida[44 + TAM_DETALLE_CUARENTENA_CON_SELLO], sello->epoch);
    }
    ponerU32(&salida[92], crc32(salida, 92));
}

bool decodificarEntradaCuarentena(const uint8_t* datos, size_t longitud, EntradaCuarentena& e) {
    e = EntradaCuarentena();
    if (longitud == TAM_ENTRADA_CUARENTENA_V1) {
        e.version = 1;
        e.motivo = (MotivoCuarentena)datos[0];
        std::memcpy(e.registro, &datos[4], TAM_REGISTRO);
        e.integra = true;  // la v1 no tiene CRC propio
        return true;
    }
    if (longitud != TAM_ENTRADA_CUARENTENA || datos[1] != VERSION_ENTRADA_CUARENTENA) return false;
    e.version = datos[1];
    e.motivo = (MotivoCuarentena)datos[0];
    std::memcpy(e.registro, &datos[4], TAM_REGISTRO);
    const uint8_t marcaSello = datos[2];
    e.haySello = marcaSello >= 1 && marcaSello <= 1 + (uint8_t)CalidadTiempo::SinSincronizar;
    if (e.haySello) {
        e.sello.calidad = (CalidadTiempo)(marcaSello - 1);
        e.sello.epoch = leerU32(&datos[44 + TAM_DETALLE_CUARENTENA_CON_SELLO]);
    }
    const size_t n = std::min<size_t>(datos[3], marcaSello != 0 ? TAM_DETALLE_CUARENTENA_CON_SELLO
                                                                  : TAM_DETALLE_CUARENTENA);
    for (size_t i = 0; i < n; ++i) {
        const char c = (char)datos[44 + i];
        e.detalle += caracterDetallePermitido(c) ? c : '_';
    }
    e.integra = crc32(datos, 92) == leerU32(&datos[92]);
    return true;
}

std::string exportarEntradaCuarentena(uint32_t indice, const uint8_t* datos, size_t longitud) {
    ObjetoJSON o;
    o.sinSigno("i", indice);
    EntradaCuarentena e;
    if (!decodificarEntradaCuarentena(datos, longitud, e)) {
        o.booleano("integra", false);
        o.cadena("error", "formato_desconocido");
        return o.cerrar();
    }
    o.sinSigno("version", e.version);
    o.cadena("motivo", nombreMotivoCuarentena(e.motivo));
    if (e.version >= 2) o.cadena("detalle", e.detalle);
    else                o.nulo("detalle");
    o.booleano("integra", e.integra);
    o.sinSigno("boot_id", leerU32(&e.registro[4]));
    o.sinSigno("seq_no", leerU32(&e.registro[8]));
    RegistroLectura r;
    o.booleano("registro_valido", decodificarRegistro(e.registro, r));
    static const char* const HEX = "0123456789abcdef";
    std::string hex;
    hex.reserve(TAM_REGISTRO * 2);
    for (size_t i = 0; i < TAM_REGISTRO; ++i) {
        hex += HEX[e.registro[i] >> 4];
        hex += HEX[e.registro[i] & 0x0F];
    }
    o.cadena("registro", hex);
    // HU-07 esc. 1: la hora con la que salió el payload rechazado.
    if (e.version >= 2) {
        if (e.haySello && e.sello.calidad != CalidadTiempo::SinSincronizar) {
            o.cadena("captured_at", formatearISO8601(e.sello.epoch));
        } else {
            o.nulo("captured_at");
        }
        if (e.haySello) o.cadena("time_quality", nombreCalidadTiempo(e.sello.calidad));
        else            o.nulo("time_quality");
    }
    return o.cerrar();
}

ResultadoEnvio resultadoDeAck(EstadoAck estado, bool huellaCoincide) {
    // IOT-008: sin la huella de lo publicado el acuse no decide nada (ni
    // libera ni manda a cuarentena, que sin espacio descarta): se reintenta.
    if (!huellaCoincide) return ResultadoEnvio::Fallo;
    if (estado == EstadoAck::Rechazado) return ResultadoEnvio::Rechazado;
    return ackAutorizaLiberar(estado) ? ResultadoEnvio::Confirmado : ResultadoEnvio::Fallo;
}

}  // namespace core
