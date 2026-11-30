#ifndef CORE_COLA_LECTURAS_H
#define CORE_COLA_LECTURAS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "Ack.h"
#include "Registro.h"
#include "Tiempo.h"

namespace core {

/**
 * Buffer offline FIFO de lecturas (HU-06 / HU-07 / HU-48), sin tocar flash.
 *
 * ESTRUCTURA EN LITTLEFS
 * ----------------------
 *   /tt/q/00000001.bin   segmento más antiguo: hasta N registros de 40 B
 *   /tt/q/00000002.bin
 *   ...
 *   /tt/cursor.bin       próximo registro sin acuse lógico (+ CRC)
 *   /tt/cuarentena2.bin  registros rechazados o corruptos con su motivo (nunca se
 *                        borran en silencio). /tt/cuarentena.bin, si existe, es
 *                        la cuarentena v1 de un firmware previo: se conserva
 *                        intacta y se exporta igual.
 *
 * Solo se escribe al final del último segmento. Se libera un segmento
 * completo solo cuando TODOS sus registros recibieron acuse lógico (o fueron
 * movidos a cuarentena). Nada se sobrescribe.
 *
 * POLÍTICAS
 * ---------
 *  - 80 %: aviso una sola vez al cruzar el umbral (se rearma bajo el 70 %).
 *  - 100 %: la lectura nueva NO se guarda; se preservan las antiguas y se
 *    incrementa un contador PERSISTENTE de muestras no almacenadas, con el
 *    periodo afectado (boot_id/seq_no/época inicial y final). Ninguna pérdida
 *    queda silenciosa y el hueco se ve además como salto en `seq_no`.
 *  - Reinicio: se recuperan los segmentos existentes; un segmento con cola
 *    parcial (escritura interrumpida por un corte) se sella y se lee solo
 *    hasta el último registro completo. Un registro con CRC inválido no se
 *    publica: se copia a cuarentena con su motivo y la cola sigue.
 *  - Cuarentena (HU-07 esc. 1): un rechazo del backend, un registro corrupto
 *    o uno inválido se copian con su motivo (y el del backend) y la FIFO
 *    SIEMPRE sigue. Llena la cuarentena nominal, el desborde sigue sin tope de
 *    entradas mientras haya espacio físico sobrante: bytes libres reales por
 *    encima de la reserva y de los bloques que la cola necesita para su
 *    capacidad nominal (los rechazados no le quitan sitio a lecturas nuevas).
 *    Límite físico (ADR-02, decisión provisional): sin ese espacio el registro
 *    se RETIENE en su segmento (/tt/retenidos.bin anota segmento, posición,
 *    motivo, motivo del backend y hora publicada antes de mover el cursor): no se borra, no se reenvía y la FIFO
 *    sigue. El segmento no se libera mientras retenga algo, salvo que una
 *    lectura nueva necesite su sitio: las lecturas de la cadena de frío tienen
 *    prioridad y entonces los retenidos se cuentan como descartados en NVS.
 *    Cuando vuelve a haber sitio, el drenaje los pasa a la cuarentena.
 *    Pasado `maxSegmentosRetenidos` (o con `retenerSinEspacio = false`) se
 *    descarta con evidencia persistente en NVS (total y la identidad del
 *    último) y el drenaje lo informa para el evento `registros_en_cuarentena`.
 *
 * El acceso real a LittleFS y la exclusión mutua entre núcleos viven en
 * `storage/BufferLittleFS`; esta clase se prueba en el host con un almacén
 * en memoria que simula cortes y escrituras parciales.
 */

/// Almacén de segmentos y metadatos. La implementación real es LittleFS.
class AlmacenSegmentos {
public:
    virtual ~AlmacenSegmentos() = default;

    virtual std::vector<uint32_t> listarSegmentos() = 0;
    virtual size_t tamanoSegmento(uint32_t id) = 0;
    /// Añade al final (crea el segmento si no existe). Devuelve los bytes
    /// escritos: menos que `longitud` = escritura parcial.
    virtual size_t anexar(uint32_t id, const uint8_t* datos, size_t longitud) = 0;
    virtual bool leer(uint32_t id, size_t desplazamiento, uint8_t* datos, size_t longitud) = 0;
    virtual bool borrarSegmento(uint32_t id) = 0;

    /// Metadatos pequeños (cursor). Reemplazo atómico del contenido.
    virtual bool leerMeta(const char* nombre, uint8_t* datos, size_t longitud) = 0;
    virtual bool escribirMeta(const char* nombre, const uint8_t* datos, size_t longitud) = 0;

    /// Cuarentena: archivo aparte de solo-anexar.
    virtual size_t tamanoCuarentena() = 0;
    virtual size_t anexarCuarentena(const uint8_t* datos, size_t longitud) = 0;
    /// Lectura para exportarla (comando `cuarentena`).
    virtual bool leerCuarentena(size_t desplazamiento, uint8_t* datos, size_t longitud) = 0;

    /// Bytes libres en el sistema de archivos (margen de seguridad).
    virtual size_t bytesLibres() = 0;
};

/// Estado persistente de las muestras no almacenadas por saturación.
struct EstadoPerdidas {
    uint32_t total = 0;          ///< acumulado histórico (no se reinicia)
    uint32_t episodio = 0;       ///< muestras perdidas en el episodio vigente/último
    bool episodioAbierto = false;
    uint32_t desdeBoot = 0, desdeSeq = 0, desdeEpoch = 0;
    uint32_t hastaBoot = 0, hastaSeq = 0, hastaEpoch = 0;

    /// HU-07 esc. 1: registros que iban a cuarentena y no cupieron ni en su
    /// desborde (acumulado histórico) e identidad del último. No es una
    /// saturación del buffer: no abre episodio ni dispara `buffer_saturado`.
    uint32_t cuarentenaDescartados = 0;
    uint32_t descarteBoot = 0, descarteSeq = 0;
    uint8_t descarteMotivo = 0;  ///< MotivoCuarentena
    /// HU-06 esc. 3: rango del último lote descartado (desde = primero; hasta
    /// = descarteBoot/descarteSeq) y cuántos registros tenía. Un descarte
    /// suelto es un lote de uno; un segmento retenido que cede su sitio, varios.
    uint32_t descarteDesdeBoot = 0, descarteDesdeSeq = 0;
    uint32_t descarteLote = 0;
};

/// Persistencia del contador de pérdidas. Va FUERA de LittleFS (NVS en el
/// ESP32): justo cuando hay que escribirlo, LittleFS está lleno.
class PersistenciaPerdidas {
public:
    virtual ~PersistenciaPerdidas() = default;
    virtual bool cargar(EstadoPerdidas& estado) = 0;
    virtual bool guardar(const EstadoPerdidas& estado) = 0;
};

struct ConfigCola {
    uint32_t registrosPorSegmento = 100;  ///< 100 × 40 B = 4000 B ≈ 1 bloque de 4 KB
    uint32_t maxSegmentos = 300;          ///< 30 000 lecturas ≈ 83 h a 10 s (intervalo vigente)
    uint8_t umbralAvisoPct = 80;
    uint8_t umbralRearmePct = 70;
    /// Cuarentena nominal: estas entradas se admiten siempre (su espacio está
    /// presupuestado en la partición, ver `bytesMinimosParticionConCuarentena`).
    /// HU-07 esc. 1: pasadas estas, el desborde no tiene tope de entradas; lo
    /// limita el espacio físico que la cola no necesita (ver `cuarentenarCabeza`).
    uint32_t maxRegistrosCuarentena = 250;
    size_t reservaBytesLibres = 16 * 1024;  ///< margen para cursor, CA y COW de LittleFS
    /// Bloque de LittleFS: LittleFS ocupa y libera espacio por bloques enteros.
    size_t tamBloqueFs = 4096;
    /// HU-07 esc. 1 / ADR-02 (decisión provisional, pendiente de ratificar con
    /// el asesor): sin sitio en la cuarentena ni en su desborde, el registro se
    /// RETIENE en su segmento (no se borra) y la FIFO sigue. `false` vuelve a la
    /// política previa: descartarlo con evidencia persistente en NVS.
    bool retenerSinEspacio = true;
    /// Segmentos que pueden quedar retenidos fuera de la FIFO. No le quitan
    /// capacidad a la cola: cuando una lectura nueva necesita su sitio, el más
    /// antiguo se borra y sus retenidos se cuentan como descartados (NVS).
    /// Pasado el tope, el siguiente se descarta con evidencia, como antes.
    uint32_t maxSegmentosRetenidos = 30;
};

/// Formato de /tt/retenidos.bin: como mucho estos segmentos y estos registros
/// por segmento (mapa de bits de 16 B). Con más registros por segmento no se
/// retiene (se descarta con evidencia, como antes).
constexpr uint32_t MAX_SEGMENTOS_RETENIDOS = 32;
constexpr uint32_t MAX_REGISTROS_SEGMENTO_RETENIDO = 128;
/// Diccionario de /tt/retenidos.bin: combinaciones distintas (motivo, detalle
/// del backend, hora con la que salió) que pueden convivir entre los
/// retenidos. Una entrada sin referencias se reutiliza.
constexpr uint32_t MAX_DESCRIPTORES_RETENIDOS = 9;

/// Bloques que se dejan para metadatos de directorio y copia en escritura de
/// LittleFS al dimensionar la partición (300 entradas de directorio ocupan
/// varios pares de metadatos).
constexpr size_t BLOQUES_METADATOS_LITTLEFS = 16;

/// Bytes mínimos de la partición LittleFS para la capacidad nominal de la
/// cola: un bloque por segmento (4000 B caben en uno de 4096), la reserva
/// libre que exige `guardar` y los metadatos. Con menos, la cola se satura
/// antes de llegar a `capacidadRegistros()`.
size_t bytesMinimosParticion(const ConfigCola& config, size_t tamBloque = 4096);

/// Entradas que pudo dejar la cuarentena v1 de un firmware previo (su tope
/// era 250): /tt/cuarentena.bin se conserva y ocupa su espacio.
constexpr uint32_t MAX_ENTRADAS_CUARENTENA_V1 = 250;

/// Bloques de LittleFS de la cuarentena nominal en el peor caso: la v2
/// (`maxRegistrosCuarentena` × 96 B) y la v1 heredada (250 × 44 B), cada
/// archivo redondeado a bloques enteros. Los metadatos pequeños (/tt/cursor.bin,
/// /tt/sello.bin) van dentro de `BLOQUES_METADATOS_LITTLEFS`.
size_t bloquesCuarentenaNominal(const ConfigCola& config, size_t tamBloque = 4096);

/// Partición mínima para la cola nominal y la cuarentena nominal. Lo que la
/// partición tenga por encima es el espacio del desborde de la cuarentena.
size_t bytesMinimosParticionConCuarentena(const ConfigCola& config, size_t tamBloque = 4096);

enum class ResultadoGuardado { Guardado, SaturadoNoAlmacenado, ErrorEscritura };

/// HU-06 esc. 3: si un registro que no se pudo guardar cuenta como pérdida.
/// `No` solo para registros que no son lecturas (sintéticos del ensayo de
/// banco, ADR-18): el contador y el evento `buffer_saturado` cuentan
/// lecturas reales, una vez cada una (H12, SAT r1).
enum class ContarPerdidas { Si, No };
enum class EstadoCabeza { Vacia, Ok, Corrupta };

/// Motivo de cuarentena (primer byte de cada entrada).
enum class MotivoCuarentena : uint8_t {
    CrcInvalido = 1,
    PayloadInvalido = 2,
    RechazadoBackend = 3,
};

const char* nombreMotivoCuarentena(MotivoCuarentena motivo);

/**
 * Entrada de cuarentena v2 (96 B, little-endian):
 *   0      motivo (MotivoCuarentena)
 *   1      versión de entrada (2)
 *   2      sello: 0 = sin sello; 1 + CalidadTiempo con que salió el payload
 *   3      largo del detalle (0..48; 0..44 con sello)
 *   4-43   registro tal como estaba en flash (40 B, aunque esté corrupto)
 *   44-91  detalle: motivo del backend (`estado` del acuse) o del validador
 *          local; ASCII [A-Za-z0-9_.:-], relleno con 0
 *   88-91  con sello: época de captured_at publicada (0 si `unsynced`); el
 *          detalle se recorta a 44 B para dejarle sitio
 *   92-95  CRC32 de los bytes 0..91
 * HU-07 esc. 1: el sello es la hora con la que salió el payload rechazado
 * (para una lectura sin SNTP al capturar solo existía en /tt/sello.bin, que
 * el registro siguiente sobrescribe). Con el registro y el device_id basta
 * para volver a serializar ese JSON. Una imagen anterior ignora el byte 2 y
 * lee el detalle por su largo: el formato sigue siendo v2.
 * La v1 (44 B: motivo, 3 B en cero y el registro) se sigue pudiendo leer.
 */
static const size_t TAM_ENTRADA_CUARENTENA = 96;
static const size_t TAM_ENTRADA_CUARENTENA_V1 = 4 + TAM_REGISTRO;
static const size_t TAM_DETALLE_CUARENTENA = 48;
static const size_t TAM_DETALLE_CUARENTENA_CON_SELLO = 44;
static const uint8_t VERSION_ENTRADA_CUARENTENA = 2;

struct EntradaCuarentena {
    uint8_t version = 0;
    MotivoCuarentena motivo = MotivoCuarentena::CrcInvalido;
    std::string detalle;
    uint8_t registro[TAM_REGISTRO] = {0};
    bool integra = false;  ///< v2: CRC de la entrada correcto (v1 no tiene CRC)
    bool haySello = false;  ///< v2: hora con la que se publicó (solo rechazos del backend)
    SelloTiempo sello;
};

/// Arma una entrada v2. `detalle` se sanea y se recorta a 48 caracteres (44
/// si hay `sello`, la hora con la que salió el payload).
void codificarEntradaCuarentena(MotivoCuarentena motivo, const uint8_t registro[TAM_REGISTRO],
                                const std::string& detalle, uint8_t salida[TAM_ENTRADA_CUARENTENA],
                                const SelloTiempo* sello = nullptr);
/// Lee una entrada v2 (96 B) o v1 (44 B). false si la longitud o la versión no
/// corresponden; una v2 con CRC incorrecto se devuelve con `integra = false`.
bool decodificarEntradaCuarentena(const uint8_t* datos, size_t longitud, EntradaCuarentena& entrada);
/// Una línea JSON por entrada para el comando de consola `cuarentena`:
/// índice, versión, motivo, detalle, integridad, boot_id/seq_no (de los bytes
/// del registro, aunque su CRC falle), validez del registro, el registro en hex
/// y, para la v2, captured_at/time_quality con que salió (null sin sello).
std::string exportarEntradaCuarentena(uint32_t indice, const uint8_t* datos, size_t longitud);

struct InformeMontaje {
    uint32_t segmentos = 0;
    uint32_t pendientes = 0;
    uint32_t segmentosConColaParcial = 0;
    uint32_t bytesParcialesIgnorados = 0;
    uint32_t segmentosVaciosBorrados = 0;
    bool cursorReconstruido = false;
};

class ColaLecturas {
public:
    ColaLecturas(AlmacenSegmentos& almacen, PersistenciaPerdidas& perdidas, const ConfigCola& config);

    /// Reconstruye el índice desde el almacén. Llamar una vez al arrancar.
    /// Incluye `cargarPerdidas()`.
    InformeMontaje montar();

    /// Carga el contador persistente de pérdidas (NVS) sin tocar el almacén.
    /// HU-06 esc. 3: si el volumen no monta y `montar()` no se llama, cada
    /// lectura se cuenta como perdida sobre el histórico, no desde cero.
    void cargarPerdidas();

    /// Guarda una lectura al final de la cola. Política de saturación (HU-06
    /// esc. 3): con la cola llena se CONSERVA la cola y la lectura nueva NO se
    /// almacena; se cuenta como pérdida con su periodo.
    ResultadoGuardado guardar(const RegistroLectura& registro,
                              ContarPerdidas contar = ContarPerdidas::Si);

    /// Guarda `n` lecturas seguidas escribiendo cada tramo de un mismo segmento
    /// en UNA operación del almacén (una llamada a LittleFS por tramo, no por
    /// registro). Mismo resultado que `n` llamadas a `guardar`; se detiene en
    /// el primer fallo. `guardados` recibe cuántas quedaron en la cola.
    /// `ContarPerdidas::No`: el que no cupo no cuenta (sintéticos de banco).
    ResultadoGuardado guardarLote(const RegistroLectura* registros, size_t n, size_t& guardados,
                                  ContarPerdidas contar = ContarPerdidas::Si);

    /// Lee el registro más antiguo sin acuse. `bruto` recibe los 40 bytes tal
    /// como están en flash (para cuarentena si está corrupto).
    EstadoCabeza leerCabeza(RegistroLectura& registro, uint8_t bruto[TAM_REGISTRO]);

    /// Acuse lógico recibido para la cabeza: avanza el cursor y, si el
    /// segmento quedó completo y consumido, lo borra.
    bool confirmarCabeza();

    /// HU-07 esc. 1: copia la cabeza a cuarentena con su motivo y el detalle
    /// (motivo del backend o del validador) y SIEMPRE avanza: nunca bloquea la
    /// FIFO. Llena la nominal, va al desborde mientras quede espacio físico
    /// por encima de la reserva libre y de `bytesComprometidosCola()`; si no
    /// cabe, se descarta y se cuenta de forma persistente
    /// (`cuarentenaDesbordada()`, NVS). `sello`: hora con la que salió el
    /// payload rechazado (nullptr si no se publicó).
    bool cuarentenarCabeza(MotivoCuarentena motivo, const uint8_t bruto[TAM_REGISTRO],
                           const std::string& detalle = std::string(), const SelloTiempo* sello = nullptr);

    /// HU-07 esc. 1 / ADR-02: registros retenidos en su segmento porque no
    /// cabían en la cuarentena ni en su desborde (no se reenvían ni se borran).
    uint32_t retenidosEnCola() const;
    /// Segmentos que conservan algún retenido (dentro o fuera de la FIFO).
    uint32_t segmentosRetenidos() const { return (uint32_t)_retenidos.size(); }
    /// Histórico del arranque: veces que se retuvo un registro.
    uint32_t retenidosHistorico() const { return _retenidosHistorico; }
    /// Del arranque: retenidos descartados (con evidencia en NVS) porque una
    /// lectura nueva necesitó el sitio de su segmento.
    uint32_t retenidosDesalojados() const { return _retenidosDesalojados; }
    /// Retenido `indice` (por segmento y posición) como una entrada de
    /// cuarentena v2 con su motivo, el detalle del backend y la hora con la que
    /// salió, para exportarlo. Si el diccionario estaba lleno al retenerlo, el
    /// detalle es `retenido_sin_detalle` (el motivo se conserva siempre).
    bool leerRetenido(uint32_t indice, uint8_t entrada[TAM_ENTRADA_CUARENTENA]);
    /// Pasa como mucho `max` retenidos a la cuarentena si ya hay sitio y libera
    /// el segmento que deje de retener. Devuelve cuántos pasó.
    uint32_t migrarRetenidos(uint32_t max);

    /// true si la cuarentena NOMINAL está llena (lo siguiente va al desborde).
    bool cuarentenaLlena();
    /// Bytes (en bloques enteros de LittleFS) que la cola aún necesita para
    /// llegar a su capacidad nominal; el desborde de la cuarentena no los usa.
    size_t bytesComprometidosCola() const;
    /// Entradas v2 guardadas (nominal + desborde) y las que están en desborde.
    uint32_t entradasCuarentena();
    uint32_t cuarentenaEnDesborde();
    /// Lee la entrada `indice` (0 = la más antigua) para exportarla.
    bool leerEntradaCuarentena(uint32_t indice, uint8_t entrada[TAM_ENTRADA_CUARENTENA]);

    /// ADR-18 (solo banco, `buffer descartar`). Sella el último segmento para
    /// que lo que se guarde después vaya a uno nuevo y quede fuera del
    /// descarte, y devuelve su id (0 con la cola vacía).
    uint32_t prepararDescarte();
    /// Borra como mucho `maxSegmentos` segmentos de la cabeza con id hasta
    /// `ultimoId` (el de `prepararDescarte`), por tandas para no retener el
    /// cerrojo. Devuelve los registros pendientes descartados en la llamada;
    /// `quedan` indica si falta algún segmento. La cuarentena no se toca, ni
    /// los retenidos (ADR-02): su segmento sale de la FIFO pero sigue en flash.
    uint32_t descartarTanda(uint32_t ultimoId, uint32_t maxSegmentos, bool& quedan);

    // ── Estado para diagnóstico / HU-48 ─────────────────────────────────
    /// HU-48 esc. 1: el pendiente más antiguo (el próximo a enviar) y el más
    /// nuevo, leídos sin tocar la cola. Cada bandera queda en false si no hay
    /// pendientes o si ese registro no se pudo leer o está corrupto.
    void extremosPendientes(RegistroLectura& primero, bool& hayPrimero, RegistroLectura& ultimo,
                            bool& hayUltimo);
    uint32_t pendientes() const;
    uint32_t segmentos() const { return (uint32_t)_segmentos.size(); }
    uint32_t capacidadRegistros() const;
    uint8_t ocupacionPct() const;
    const EstadoPerdidas& perdidas() const { return _perdidas; }
    uint32_t cuarentenados() const { return _cuarentenados; }
    /// Histórico persistente de los que no cupieron ni en el desborde (sin
    /// espacio físico sobrante).
    uint32_t cuarentenaDesbordada() const { return _perdidas.cuarentenaDescartados; }
    uint32_t erroresEscritura() const { return _erroresEscritura; }

    /// true una vez al cruzar el umbral de aviso (80 %).
    bool consumirAvisoOcupacion(uint8_t& pct);
    /// true si el estado de pérdidas cambió desde la última consulta.
    bool consumirAvisoPerdidas(EstadoPerdidas& estado);

private:
    struct Segmento {
        uint32_t id;
        uint32_t registros;
        bool sellado;
    };

    /// Segmento que retiene registros (ADR-02): un código de 4 bits por
    /// posición. 0 = no retenido; 1..3 = motivo (MotivoCuarentena) sin detalle
    /// ni hora; 4..6 = motivo con el detalle perdido (diccionario lleno);
    /// 7..15 = entrada del diccionario `_descriptores` (motivo, detalle del
    /// backend y hora con la que salió).
    struct SegmentoRetenido {
        uint32_t id = 0;
        uint8_t codigos[MAX_REGISTROS_SEGMENTO_RETENIDO / 2] = {0};
        uint8_t codigo(uint32_t i) const { return (uint8_t)((codigos[i / 2] >> (4 * (i % 2))) & 0xFU); }
        bool tiene(uint32_t i) const { return codigo(i) != 0; }
        bool vacio() const;
        void poner(uint32_t i, uint8_t c);
        void quitar(uint32_t i) { poner(i, 0); }
    };

    /// Lo que no está en el registro y hay que conservar de un retenido.
    struct DescriptorRetenido {
        uint8_t motivo = 0;  ///< 0 = entrada libre
        uint8_t modoSello = 0;  ///< 0 sin hora; 1 = época de captura; 2 = uptime + desplazamiento
        uint8_t calidad = 0;    ///< CalidadTiempo
        uint32_t desplazamiento = 0;
        std::string detalle;
        bool operator==(const DescriptorRetenido& o) const {
            return motivo == o.motivo && modoSello == o.modoSello && calidad == o.calidad &&
                   desplazamiento == o.desplazamiento && detalle == o.detalle;
        }
    };

    int _buscarRetenido(uint32_t id) const;
    bool _estaEnFifo(uint32_t id) const;
    uint32_t _segmentosFueraDeFifo() const;
    /// Retiene la cabeza en su segmento y lo persiste ANTES de mover el cursor,
    /// con el motivo, el detalle y la hora con la que salió (si caben en el
    /// diccionario; si no, al menos el motivo).
    bool _retenerCabeza(MotivoCuarentena motivo, const std::string& detalle, const SelloTiempo* sello,
                        const uint8_t bruto[TAM_REGISTRO]);
    /// Código de 4 bits para un retenido; puede ocupar una entrada del diccionario.
    uint8_t _codigoRetenido(MotivoCuarentena motivo, const std::string& detalle, const SelloTiempo* sello,
                            const uint8_t bruto[TAM_REGISTRO]);
    bool _descriptorReferenciado(uint32_t indice) const;
    /// Rearma la entrada de cuarentena de un retenido desde su código.
    void _entradaRetenido(uint8_t codigo, const uint8_t bruto[TAM_REGISTRO],
                          uint8_t entrada[TAM_ENTRADA_CUARENTENA]) const;
    static MotivoCuarentena _motivoDeCodigo(uint8_t codigo, const DescriptorRetenido* descriptores);
    bool _persistirRetenidos();
    void _cargarRetenidos();
    /// La cabeza dejó de estar retenida (acuse o cuarentena con sitio).
    void _liberarRetenidoCabeza();
    /// La cola necesita el sitio: borra el segmento retenido más antiguo fuera
    /// de la FIFO y cuenta sus retenidos como descartados (NVS).
    bool _desalojarRetenido();

    bool _hayEspacioParaSegmentoNuevo();
    bool _hayEspacioParaDesborde();
    /// Completa con ceros una entrada de cuarentena escrita a medias (las
    /// siguientes se leen por índice × 96 B). Si no puede, se reintenta en la
    /// próxima entrada. true si el archivo quedó alineado.
    bool _alinearCuarentena();
    bool _leerRegistro(uint32_t idSegmento, uint32_t indice, RegistroLectura& registro);
    void _registrarPerdida(const RegistroLectura& r);
    void _cerrarEpisodioSiAbierto();
    bool _persistirCursor();
    void _evaluarUmbral();
    void _avanzarCursor();
    /// Borra los segmentos sellados cuyo contenido ya tiene acuse completo.
    void _normalizarCabeza();

    AlmacenSegmentos& _almacen;
    PersistenciaPerdidas& _persistencia;
    ConfigCola _config;

    std::vector<Segmento> _segmentos;  ///< ordenados por id; [0] = cabeza
    uint32_t _cursorIndice = 0;        ///< próximo registro sin acuse dentro de _segmentos[0]
    uint32_t _siguienteId = 1;

    EstadoPerdidas _perdidas;
    bool _avisoPerdidasPendiente = false;

    bool _avisoArmado = true;
    bool _avisoPendiente = false;
    uint8_t _pctAviso = 0;

    uint32_t _cuarentenados = 0;
    uint32_t _erroresEscritura = 0;

    std::vector<SegmentoRetenido> _retenidos;  ///< ordenados por id
    DescriptorRetenido _descriptores[MAX_DESCRIPTORES_RETENIDOS];
    uint32_t _retenidosHistorico = 0;
    uint32_t _retenidosDesalojados = 0;
};

// ---------------------------------------------------------------------------
// Drenaje hacia el backend
// ---------------------------------------------------------------------------

enum class ResultadoEnvio {
    Confirmado,   ///< acuse lógico committed/duplicate → liberar
    Rechazado,    ///< acuse lógico rejected → cuarentena
    Invalido,     ///< no se pudo serializar/validar → cuarentena, NO se publica
    Fallo,        ///< sin PUBACK o sin acuse lógico a tiempo → conservar y parar
    SinConexion,  ///< sin sesión → conservar y parar
};

/**
 * IOT-008: resultado de un acuse lógico. Un acuse (committed, duplicate o
 * rejected) cuya huella no corresponde a ningún JSON publicado por el nodo es
 * un Fallo: el registro se queda en la FIFO y se reintenta. No va a
 * cuarentena: sin espacio en el desborde la cuarentena descarta, y un acuse
 * ajeno o falsificado no puede bastar para sacar una lectura de la cola.
 */
ResultadoEnvio resultadoDeAck(EstadoAck estado, bool huellaCoincide);

class Transmisor {
public:
    virtual ~Transmisor() = default;
    virtual ResultadoEnvio enviar(const RegistroLectura& registro) = 0;
    /// HU-07 esc. 1: motivo del último `Rechazado`/`Invalido` (el `estado` del
    /// acuse del backend o el del validador local) para guardarlo en cuarentena.
    virtual std::string motivoRechazo() const { return std::string(); }
    /// HU-07 esc. 1: hora (captured_at + time_quality) con la que se publicó
    /// `(bootId, seqNo)` en este arranque, para guardarla en cuarentena con el
    /// rechazo. false si no se publicó.
    virtual bool selloPublicado(uint32_t bootId, uint32_t seqNo, SelloTiempo& sello) const {
        (void)bootId;
        (void)seqNo;
        (void)sello;
        return false;
    }
};

/// Exclusión mutua entre el núcleo de captura y el de red. `drenar()` la toma
/// SOLO alrededor de cada operación sobre la cola y la suelta durante
/// `enviar()`: si se mantuviera durante el PUBACK + acuse lógico (hasta ~13 s),
/// la tarea de sensores quedaría bloqueada y perdería su cadencia.
class Cerrojo {
public:
    virtual ~Cerrojo() = default;
    virtual void tomar() = 0;
    virtual void soltar() = 0;
};

struct ResumenDrenaje {
    int confirmados = 0;
    int rechazados = 0;
    int invalidos = 0;
    int corruptos = 0;
    bool detenido = false;
    /// La cuarentena nominal estaba llena: lo cuarentenado fue al desborde o,
    /// sin espacio, se descartó (ver `descartadosSinEspacio`). No detiene.
    bool cuarentenaLlena = false;
    /// HU-07 esc. 1: iban a cuarentena y no cupieron (sin espacio físico sobrante).
    int descartadosSinEspacio = 0;
    /// ADR-02: no cupieron y quedaron retenidos en su segmento (no se borran).
    int retenidosSinEspacio = 0;
    /// Retenidos que pasaron a la cuarentena al haber sitio otra vez.
    int retenidosMigrados = 0;
};

/**
 * Drena en orden FIFO estricto:
 *   1. Solo `Confirmado` (acuse lógico) libera un registro. El PUBACK no basta.
 *   2. Al primer `Fallo`/`SinConexion` se detiene: en el siguiente intento se
 *      reanuda desde el primer registro sin acuse (HU-07 esc. 2); si ya se
 *      había publicado, el backend lo deduplica (HU-11).
 *   3. Corrupto/Rechazado/Inválido → cuarentena (o su desborde) con el
 *      motivo y se sigue: uno malo no bloquea a los válidos que vienen detrás
 *      (HU-07 esc. 1). Sin ningún espacio se descarta con evidencia contable.
 *   4. Como mucho `maxPorCiclo` envíos, para ceder CPU y alimentar el watchdog.
 */
ResumenDrenaje drenar(ColaLecturas& cola, Transmisor& transmisor, int maxPorCiclo,
                      Cerrojo* cerrojo = nullptr);

}  // namespace core

#endif  // CORE_COLA_LECTURAS_H
