#include "ColaLecturas.h"

#include <algorithm>
#include <cstring>

#include "Json.h"

namespace core {

static const char* const META_CURSOR = "cursor";
static const size_t TAM_CURSOR = 20;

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
            continue;
        }
        Segmento s;
        s.id = id;
        s.registros = registros;
        s.sellado = (resto != 0) || registros >= _config.registrosPorSegmento;
        _segmentos.push_back(s);
    }
    // Solo el último segmento puede seguir abierto.
    for (size_t i = 0; i + 1 < _segmentos.size(); ++i) _segmentos[i].sellado = true;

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
    return _segmentos.size() < _config.maxSegmentos;
}

ResultadoGuardado ColaLecturas::guardar(const RegistroLectura& registro, ContarPerdidas contar) {
    uint8_t buf[TAM_REGISTRO];
    codificarRegistro(registro, buf);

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
        _almacen.borrarSegmento(cabeza.id);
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
    } else {
        // Escritura parcial: se completa con ceros para que las siguientes no
        // queden desalineadas; esta queda con CRC inválido (se exporta como dañada).
        if (escritos > 0) _alinearCuarentena();
        // Límite físico: no se bloquea la FIFO; queda evidencia persistente
        // (fuera de LittleFS) con la identidad leída de los bytes del registro.
        _perdidas.cuarentenaDescartados++;
        _perdidas.descarteBoot = leerU32(&bruto[4]);
        _perdidas.descarteSeq = leerU32(&bruto[8]);
        _perdidas.descarteMotivo = (uint8_t)motivo;
        _persistencia.guardar(_perdidas);
    }
    _avanzarCursor();
    return _persistirCursor();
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
        _almacen.borrarSegmento(cabeza.id);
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
    for (int operaciones = 0; operaciones < maxPorCiclo; ++operaciones) {
        RegistroLectura registro;
        uint8_t bruto[TAM_REGISTRO];
        EstadoCabeza estado;
        // HU-07 esc. 1: nunca detiene; anota si se usó el desborde o se descartó.
        auto cuarentenar = [&](MotivoCuarentena motivo, const std::string& detalle,
                               const SelloTiempo* sello = nullptr) {
            if (cola.cuarentenaLlena()) r.cuarentenaLlena = true;
            const uint32_t antes = cola.cuarentenaDesbordada();
            cola.cuarentenarCabeza(motivo, bruto, detalle, sello);
            r.descartadosSinEspacio += (int)(cola.cuarentenaDesbordada() - antes);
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
