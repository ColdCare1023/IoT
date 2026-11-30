#ifndef CORE_MONTAJE_BUFFER_H
#define CORE_MONTAJE_BUFFER_H

#include <cstdint>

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
 *      intentos) se escribe en NVS ANTES de formatear.
 *   4. Formatear o no (`formatearSiNoMonta`) es una DECISIÓN PENDIENTE del
 *      equipo: formatear conserva la continuidad del monitoreo pero pierde
 *      TODO lo que hubiera en la partición (con el valor por defecto, el
 *      criterio de HU-06 esc. 2 no se cumple en este caso); no formatear la
 *      deja intacta a costa de operar sin buffer, con cada lectura contada
 *      como perdida. Intacta no significa recuperable: en `produccion` la
 *      descarga UART está desactivada por eFuse y littlefs va cifrada, así que
 *      esptool read_flash no sirve; un volcado exigiría un comando del propio
 *      firmware (esp_partition_read), que no existe. Por defecto se mantiene
 *      el comportamiento previo (formatear).
 *
 * Los reintentos cubren un fallo transitorio; ante un superbloque dañado
 * (fallo determinista) rara vez ayudan.
 *
 * Límite: con el sistema de archivos sin montar no se puede distinguir
 * archivo por archivo cuál está corrupto (eso lo hace `ColaLecturas::montar`
 * una vez montado); el descarte selectivo solo aplica a un volumen que monta.
 */

/// Operaciones del sistema de archivos que necesita el montaje.
class SistemaArchivos {
public:
    virtual ~SistemaArchivos() = default;
    virtual bool hayParticion() = 0;
    virtual bool montar() = 0;            ///< sin formatear
    virtual bool formatearYMontar() = 0;
    virtual void esperar(uint32_t ms) = 0;
};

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
};

enum class ResultadoMontaje : uint8_t { Montado, Formateado, SinParticion, Fallido };

const char* nombreResultadoMontaje(ResultadoMontaje r);

struct PoliticaMontaje {
    uint32_t intentos = 3;
    uint32_t esperaMs = 250;
    bool formatearSiNoMonta = true;  ///< DECISIÓN PENDIENTE (ver arriba)
};

struct InformeMontajeFS {
    ResultadoMontaje resultado = ResultadoMontaje::Fallido;
    uint32_t intentosFallidos = 0;
    /// false si hacía falta escribir evidencia y NVS no la aceptó.
    bool evidenciaPersistida = true;
    EvidenciaMontaje evidencia;
};

InformeMontajeFS montarSistemaArchivos(SistemaArchivos& fs, PersistenciaMontaje& persistencia, uint32_t bootId,
                                       const PoliticaMontaje& politica);

}  // namespace core

#endif  // CORE_MONTAJE_BUFFER_H
