#include "SelloEnvio.h"

#include "Payload.h"

namespace core {

static void ponerU32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

static uint32_t leerU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void SelloEnvio::_cargar() {
    _cargado = true;
    uint8_t b[TAM_SELLO_ENVIO];
    if (!_persistencia.cargar(b)) return;
    if (b[0] != 'S' || b[1] != 'E' || b[2] != 'L' || b[3] != '1') return;
    if (crc32(b, 20) != leerU32(&b[20])) return;  // dañado: se ignora
    if (b[16] > (uint8_t)CalidadTiempo::SinSincronizar) return;
    _bootId = leerU32(&b[4]);
    _seqNo = leerU32(&b[8]);
    _sello.epoch = leerU32(&b[12]);
    _sello.calidad = (CalidadTiempo)b[16];
    _hay = true;
}

SelloTiempo SelloEnvio::obtener(const RegistroLectura& r, const BaseTiempo& base) {
    if (!_cargado) _cargar();
    if (_hay && _bootId == r.bootId && _seqNo == r.seqNo) {
        _nuevo = false;  // ya salió en un intento anterior: queda fijo
        return _sello;
    }

    const SelloTiempo nuevo = sellarTiempo(r, base);
    // Con hora SNTP en la captura el resultado ya es fijo: no se escribe flash.
    if (nuevo.calidad == CalidadTiempo::Sincronizado) return nuevo;

    uint8_t b[TAM_SELLO_ENVIO] = {0};
    b[0] = 'S';
    b[1] = 'E';
    b[2] = 'L';
    b[3] = '1';
    ponerU32(&b[4], r.bootId);
    ponerU32(&b[8], r.seqNo);
    ponerU32(&b[12], nuevo.epoch);
    b[16] = (uint8_t)nuevo.calidad;
    ponerU32(&b[20], crc32(b, 20));
    _persistido = _persistencia.guardar(b);
    if (!_persistido) _errores++;

    _hay = true;
    _nuevo = true;
    _bootId = r.bootId;
    _seqNo = r.seqNo;
    _sello = nuevo;
    return nuevo;
}

void SelloEnvio::anularSiNoSalio(const RegistroLectura& r) {
    if (!_hay || !_nuevo || _bootId != r.bootId || _seqNo != r.seqNo) return;
    _hay = false;
    _nuevo = false;
    if (!_persistido) return;
    // Un blob sin la firma 'SEL1' se ignora al cargar: tras un reinicio el
    // registro también se resuelve de nuevo.
    const uint8_t vacio[TAM_SELLO_ENVIO] = {0};
    if (!_persistencia.guardar(vacio)) _errores++;
    _persistido = false;
}

}  // namespace core
