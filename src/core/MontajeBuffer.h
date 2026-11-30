#ifndef CORE_MONTAJE_BUFFER_H
#define CORE_MONTAJE_BUFFER_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ColaLecturas.h"
#include "Registro.h"

namespace core {

/**
 * HU-06 esc. 2: montaje de LittleFS sin borrar registros válidos a la ligera.
 *
 * Antes, al primer fallo de `LittleFS.begin(false)` se formateaba la
 * partición entera: un fallo transitorio borraba también los registros
 * válidos, y la única evidencia era `fs_formateado` en el evento `arranque`
 * (que ni siquiera sobrevive si el nodo se corta antes de publicarlo).
 *
 * Política:
 *   1. Sin la partición etiquetada no hay nada que formatear (`SinParticion`).
 *   2. Se reintenta el montaje `intentos` veces con una espera entre medias.
 *      Si monta, no se formatea; los reintentos quedan contados en NVS.
 *   3. Si no monta en ninguno, la evidencia (conteo histórico, boot_id e
 *      intentos) se escribe en NVS ANTES de formatear, junto con un VOLCADO
 *      acotado: los primeros 256 B de los bloques 0 y 1 de la partición (el par
 *      de metadatos con el superbloque de LittleFS), leídos en crudo
 *      (esp_partition_read, que descifra en `produccion`). Así el formateo no
 *      borra la única evidencia de por qué no montó; se exporta con el comando
 *      de consola `volcado` (consola desbloqueada).
 *   4. Formatear o no (`formatearSiNoMonta`) es una DECISIÓN PENDIENTE del
 *      equipo: formatear conserva la continuidad del monitoreo pero pierde
 *      TODO lo que hubiera en la partición (con el valor por defecto, el
 *      criterio de HU-06 esc. 2 no se cumple en este caso); no formatear la
 *      deja intacta a costa de operar sin buffer, con cada lectura contada
 *      como perdida. Intacta no significa recuperable: en `produccion` la
 *      descarga UART está desactivada por eFuse y littlefs va cifrada, así que
 *      esptool read_flash no sirve; el volcado del punto 3 lo hace el propio
 *      firmware. Por defecto se formatea (decisión provisional, pendiente de
 *      ratificar con el asesor: continuidad del monitoreo, con la evidencia y
 *      el volcado ya en NVS).
 *
 * Los reintentos cubren un fallo transitorio; ante un superbloque dañado
 * (fallo determinista) rara vez ayudan.
 *
 *   5. Antes de formatear se RESCATAN en crudo los registros válidos (marca,
 *      versión y CRC32 de cada registro de 40 B), hasta `maxRescate` (los más
 *      recientes, sin repetir identidad, en orden FIFO). Solo se descarta lo
 *      que falla el CRC. Tras formatear vuelven a la cola (`reponerRescatados`).
 *      Decisión provisional, pendiente de ratificar con el asesor.
 *
 * Límite: con el sistema de archivos sin montar no se distinguen archivos,
 * sino registros; por encima de `maxRescate` los más antiguos se pierden
 * (contados en `rescateFueraDeTope`).
 */

/// Operaciones del sistema de archivos que necesita el montaje.
class SistemaArchivos {
public:
    virtual ~SistemaArchivos() = default;
    virtual bool hayParticion() = 0;
    virtual bool montar() = 0;            ///< sin formatear
    virtual bool formatearYMontar() = 0;
    virtual void esperar(uint32_t ms) = 0;
    /// Lectura en crudo de la partición (sin montar). false si no se pudo.
    virtual bool leerCrudo(size_t desplazamiento, uint8_t* datos, size_t longitud) = 0;
    /// Tamaño de la partición para el rescate en crudo (0 = no se rescata).
    virtual size_t bytesParticion() { return 0; }
};

/// HU-06 esc. 2: volcado acotado de la partición antes de formatear.
constexpr size_t VOLCADO_TAM_BLOQUE_FS = 4096;     ///< bloque de LittleFS en el ESP32
constexpr size_t VOLCADO_BLOQUES = 2;              ///< par de metadatos 0/1 (superbloque)
constexpr size_t VOLCADO_BYTES_POR_BLOQUE = 256;   ///< cabe en una entrada de NVS
/// 'V''O''L''1', boot_id, intentos fallidos, bytes leídos, 512 B, CRC32 de 0..527.
constexpr size_t TAM_VOLCADO_MONTAJE = 16 + VOLCADO_BLOQUES * VOLCADO_BYTES_POR_BLOQUE + 4;

struct VolcadoMontaje {
    uint32_t bootId = 0;
    uint32_t intentosFallidos = 0;
    uint32_t bytesLeidos = 0;  ///< 0..512: lo que se pudo leer en crudo
    uint8_t datos[VOLCADO_BLOQUES * VOLCADO_BYTES_POR_BLOQUE] = {0};
};

void codificarVolcadoMontaje(const VolcadoMontaje& v, uint8_t salida[TAM_VOLCADO_MONTAJE]);
/// false si la longitud, la marca o el CRC no corresponden.
bool decodificarVolcadoMontaje(const uint8_t* datos, size_t longitud, VolcadoMontaje& v);
/// Una línea JSON para el comando `volcado`: boot_id, intentos, bytes leídos,
/// integridad, si aparece la marca "littlefs" del superbloque y los datos en hex.
std::string exportarVolcadoMontaje(const uint8_t* datos, size_t longitud);

/// Evidencia persistente (NVS: debe sobrevivir justo al formateo de LittleFS).
struct EvidenciaMontaje {
    uint32_t formateos = 0;             ///< histórico de formateos por fallo de montaje
    uint32_t ultimoFormateoBoot = 0;    ///< boot_id del último
    uint32_t montajesConReintento = 0;  ///< histórico: montó, pero no al primer intento
    uint32_t montajesFallidos = 0;      ///< histórico: no montó y no se formateó
    uint32_t fallosUltimoEpisodio = 0;  ///< intentos fallidos del último episodio
};

class PersistenciaMontaje {
public:
    virtual ~PersistenciaMontaje() = default;
    virtual bool cargar(EvidenciaMontaje& evidencia) = 0;
    virtual bool guardar(const EvidenciaMontaje& evidencia) = 0;
    /// Volcado acotado (NVS, clave propia): se sobrescribe con el último fallo.
    virtual bool guardarVolcado(const uint8_t datos[TAM_VOLCADO_MONTAJE]) = 0;
};

enum class ResultadoMontaje : uint8_t { Montado, Formateado, SinParticion, Fallido };

const char* nombreResultadoMontaje(ResultadoMontaje r);

struct PoliticaMontaje {
    uint32_t intentos = 3;
    uint32_t esperaMs = 250;
    bool formatearSiNoMonta = true;  ///< decisión provisional (ver arriba)
    bool volcarAntesDeFormatear = true;
    /// HU-06 esc. 2: registros válidos que se rescatan en crudo antes de
    /// formatear (RAM acotada; 0 = sin rescate). Ver `montarSistemaArchivos`.
    uint32_t maxRescate = 0;
};

struct InformeMontajeFS {
    ResultadoMontaje resultado = ResultadoMontaje::Fallido;
    uint32_t intentosFallidos = 0;
    /// false si hacía falta escribir evidencia y NVS no la aceptó.
    bool evidenciaPersistida = true;
    EvidenciaMontaje evidencia;
    /// HU-06 esc. 2: el volcado acotado quedó en NVS (solo si no montó).
    bool volcadoGuardado = false;
    uint32_t volcadoBytes = 0;
    /// HU-06 esc. 2: registros válidos (CRC correcto) hallados en crudo antes
    /// de formatear, sin repetir identidad y en orden (boot_id, seq_no).
    /// `BufferLittleFS` los vuelve a guardar en la cola recién formateada.
    std::vector<RegistroLectura> rescatados;
    uint32_t rescateCorruptos = 0;    ///< con marca de registro pero CRC inválido
    /// Válidos que no cupieron en `maxRescate` (cota superior: la copia vieja
    /// de uno que no cupo puede contarse otra vez).
    uint32_t rescateFueraDeTope = 0;
    bool rescateCompleto = false;     ///< se leyó toda la partición
    /// Cuántos había en `rescatados` (BufferLittleFS libera el vector al reponerlos).
    uint32_t rescatadosHallados = 0;
};

InformeMontajeFS montarSistemaArchivos(SistemaArchivos& fs, PersistenciaMontaje& persistencia, uint32_t bootId,
                                       const PoliticaMontaje& politica);

/// HU-06 esc. 2: vuelve a guardar en la cola (recién formateada) los
/// registros rescatados en crudo, en orden FIFO. Devuelve cuántos quedaron.
/// Se reenvían: lo que ya tenía acuse vuelve del backend como `duplicate`
/// (HU-11) y se libera; un rescatado que estaba en cuarentena vuelve a ella.
size_t reponerRescatados(ColaLecturas& cola, const std::vector<RegistroLectura>& rescatados);

}  // namespace core

#endif  // CORE_MONTAJE_BUFFER_H
