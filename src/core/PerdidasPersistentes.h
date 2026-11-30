#ifndef CORE_PERDIDAS_PERSISTENTES_H
#define CORE_PERDIDAS_PERSISTENTES_H

#include <cstddef>
#include <cstdint>

#include "ColaLecturas.h"

namespace core {

/**
 * Formato en NVS de `EstadoPerdidas` (HU-06 esc. 3, HU-07 esc. 1).
 *
 *   "perdidas"  (44 B) PER1, SIN CAMBIOS respecto del firmware previo:
 *               'P''E''R''1', total, episodio, episodio abierto, desde
 *               (boot, seq, época), hasta (boot, seq, época), CRC32 de 0..39.
 *   "cuar_desc" (24 B) descartes de cuarentena sin espacio: 'C''Q''D''1',
 *               total, boot_id y seq_no del último, motivo, CRC32 de 0..19.
 *   "cuar_rango" (20 B) rango del último lote descartado: 'C''Q''R''1',
 *               boot_id y seq_no del primero, cuántos, CRC32 de 0..15.
 *
 * Claves separadas a propósito: el firmware admite rollback OTA y el previo
 * lee "perdidas" con un búfer de 44 B; Preferences::getBytes devuelve 0 si el
 * blob es mayor, así que agrandarla haría que, tras volver a la imagen
 * anterior, `perdidas_total` y el episodio abierto empezaran de cero. La
 * imagen previa ignora "cuar_desc".
 */

static const char* const CLAVE_NVS_PERDIDAS = "perdidas";
static const char* const CLAVE_NVS_DESCARTES_CUARENTENA = "cuar_desc";
static const size_t TAM_NVS_PERDIDAS = 44;
static const size_t TAM_NVS_DESCARTES_CUARENTENA = 24;
static const char* const CLAVE_NVS_RANGO_DESCARTES = "cuar_rango";
static const size_t TAM_NVS_RANGO_DESCARTES = 20;

/// Blobs pequeños con nombre (NVS en el nodo).
class AlmacenClaves {
public:
    virtual ~AlmacenClaves() = default;
    /// Bytes leídos; 0 si no existe o si el blob es mayor que `maximo`.
    virtual size_t leer(const char* clave, uint8_t* datos, size_t maximo) = 0;
    virtual bool escribir(const char* clave, const uint8_t* datos, size_t longitud) = 0;
};

void codificarPerdidasNVS(const EstadoPerdidas& e, uint8_t salida[TAM_NVS_PERDIDAS]);
/// Solo rellena los campos de PER1.
bool decodificarPerdidasNVS(const uint8_t* datos, size_t longitud, EstadoPerdidas& e);
void codificarDescartesCuarentenaNVS(const EstadoPerdidas& e, uint8_t salida[TAM_NVS_DESCARTES_CUARENTENA]);
/// Solo rellena los campos de descartes de cuarentena.
bool decodificarDescartesCuarentenaNVS(const uint8_t* datos, size_t longitud, EstadoPerdidas& e);

void codificarRangoDescartesNVS(const EstadoPerdidas& e, uint8_t salida[TAM_NVS_RANGO_DESCARTES]);
/// Solo rellena el rango del último lote descartado.
bool decodificarRangoDescartesNVS(const uint8_t* datos, size_t longitud, EstadoPerdidas& e);

/// `PersistenciaPerdidas` sobre las tres claves. Solo reescribe la que cambió
/// (NVS se desgasta y `guardar` se llama en cada pérdida).
class PerdidasEnClaves : public PersistenciaPerdidas {
public:
    explicit PerdidasEnClaves(AlmacenClaves& claves) : _claves(claves) {}
    /// true si se leyó íntegra la clave de pérdidas o la de descartes.
    bool cargar(EstadoPerdidas& estado) override;
    bool guardar(const EstadoPerdidas& estado) override;

private:
    AlmacenClaves& _claves;
    bool _hayPer1 = false, _hayDescartes = false;
    uint8_t _per1[TAM_NVS_PERDIDAS] = {0};
    uint8_t _descartes[TAM_NVS_DESCARTES_CUARENTENA] = {0};
    bool _hayRango = false;
    uint8_t _rango[TAM_NVS_RANGO_DESCARTES] = {0};
};

}  // namespace core

#endif  // CORE_PERDIDAS_PERSISTENTES_H
