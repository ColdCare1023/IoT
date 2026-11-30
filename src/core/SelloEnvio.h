#ifndef CORE_SELLO_ENVIO_H
#define CORE_SELLO_ENVIO_H

#include <cstddef>
#include <cstdint>

#include "Registro.h"
#include "Tiempo.h"

namespace core {

/**
 * HU-11 esc. 2: el reintento conserva la identidad Y EL MISMO PAYLOAD.
 *
 * El JSON se genera al publicar desde el registro binario (ver Registro.h);
 * todo es determinista salvo la hora de una lectura capturada sin SNTP, que
 * depende de la base época↔uptime vigente: entre dos intentos puede pasar de
 * `unsynced` a `sntp_backfilled` (llegó SNTP), moverse unos segundos (una
 * resincronización dentro de la tolerancia de IOT-007) o volver a `unsynced`
 * (el nodo reinició y la base ya no es de ese arranque).
 *
 * Por eso la hora se FIJA en el primer envío y se reutiliza en todos los
 * reintentos del mismo (boot_id, seq_no):
 *   - Si dependía de la base, se guarda en flash ANTES de publicar, así un
 *     reintento tras un reinicio también sale con los mismos bytes.
 *   - Con hora SNTP en la captura no depende de nada: no se escribe.
 *   - El drenaje es FIFO estricto: solo hace falta el sello de la cabeza.
 * Consecuencia buscada: el retrofechado se hace antes del primer envío o no
 * se hace; una lectura que salió `unsynced` no cambia después (el backend la
 * reancla por boot_id/uptime_s).
 *   - Excepción: si ese primer intento ni siquiera llegó a publicarse (sin
 *     sesión MQTT al llamar a publicar), no salió nada del nodo y el sello
 *     se anula (`anularSiNoSalio`). Una publicación que falló a medias (sin
 *     PUBACK o la sesión cayó durante el envío) sí cuenta como enviada: el
 *     broker pudo recibirla.
 *
 * Formato (24 B, little-endian): 'S''E''L''1', boot_id, seq_no, época,
 * calidad (1 B) + 3 B en cero, CRC32 de los bytes 0..19.
 */

static const size_t TAM_SELLO_ENVIO = 24;

/// Persistencia del sello. En el nodo: /tt/sello.bin en LittleFS (reemplazo
/// atómico al cerrar), junto al cursor de la cola.
class PersistenciaSello {
public:
    virtual ~PersistenciaSello() = default;
    virtual bool cargar(uint8_t datos[TAM_SELLO_ENVIO]) = 0;
    virtual bool guardar(const uint8_t datos[TAM_SELLO_ENVIO]) = 0;
};

class SelloEnvio {
public:
    explicit SelloEnvio(PersistenciaSello& persistencia) : _persistencia(persistencia) {}

    /// Hora con la que `r` salió la primera vez; si nunca salió, la resuelve
    /// con `base` y (si depende de la base) la guarda antes de devolverla.
    SelloTiempo obtener(const RegistroLectura& r, const BaseTiempo& base);

    /// Llamar si el intento de `r` NO llegó a salir del nodo (no había sesión
    /// MQTT al publicar): si el sello lo creó ese mismo intento, se descarta
    /// (en RAM y en flash) y el siguiente intento lo resuelve de nuevo. Un
    /// sello de un intento que sí salió nunca se anula.
    void anularSiNoSalio(const RegistroLectura& r);

    /// Veces que no se pudo guardar el sello. La copia en RAM mantiene los
    /// bytes dentro del arranque; tras un reinicio ese registro podría salir
    /// con otra hora.
    uint32_t erroresPersistencia() const { return _errores; }

private:
    void _cargar();

    PersistenciaSello& _persistencia;
    bool _cargado = false;
    bool _hay = false;
    uint32_t _bootId = 0;
    uint32_t _seqNo = 0;
    SelloTiempo _sello;
    bool _nuevo = false;       ///< el sello lo creó el último `obtener` (primer intento)
    bool _persistido = false;  ///< y quedó escrito en flash
    uint32_t _errores = 0;
};

}  // namespace core

#endif  // CORE_SELLO_ENVIO_H
