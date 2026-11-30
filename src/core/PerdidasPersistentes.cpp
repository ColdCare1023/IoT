#include "PerdidasPersistentes.h"

#include <cstring>

namespace core {

static void ponerU32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

static uint32_t leerU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void codificarPerdidasNVS(const EstadoPerdidas& e, uint8_t b[TAM_NVS_PERDIDAS]) {
    b[0] = 'P'; b[1] = 'E'; b[2] = 'R'; b[3] = '1';
    ponerU32(&b[4], e.total);
    ponerU32(&b[8], e.episodio);
    ponerU32(&b[12], e.episodioAbierto ? 1u : 0u);
    ponerU32(&b[16], e.desdeBoot);
    ponerU32(&b[20], e.desdeSeq);
    ponerU32(&b[24], e.desdeEpoch);
    ponerU32(&b[28], e.hastaBoot);
    ponerU32(&b[32], e.hastaSeq);
    ponerU32(&b[36], e.hastaEpoch);
    ponerU32(&b[40], crc32(b, 40));
}

bool decodificarPerdidasNVS(const uint8_t* b, size_t n, EstadoPerdidas& e) {
    if (n != TAM_NVS_PERDIDAS || b[0] != 'P' || b[1] != 'E' || b[2] != 'R' || b[3] != '1') return false;
    if (crc32(b, 40) != leerU32(&b[40])) return false;
    e.total = leerU32(&b[4]);
    e.episodio = leerU32(&b[8]);
    e.episodioAbierto = leerU32(&b[12]) != 0;
    e.desdeBoot = leerU32(&b[16]);
    e.desdeSeq = leerU32(&b[20]);
    e.desdeEpoch = leerU32(&b[24]);
    e.hastaBoot = leerU32(&b[28]);
    e.hastaSeq = leerU32(&b[32]);
    e.hastaEpoch = leerU32(&b[36]);
    return true;
}

void codificarDescartesCuarentenaNVS(const EstadoPerdidas& e, uint8_t b[TAM_NVS_DESCARTES_CUARENTENA]) {
    b[0] = 'C'; b[1] = 'Q'; b[2] = 'D'; b[3] = '1';
    ponerU32(&b[4], e.cuarentenaDescartados);
    ponerU32(&b[8], e.descarteBoot);
    ponerU32(&b[12], e.descarteSeq);
    ponerU32(&b[16], e.descarteMotivo);
    ponerU32(&b[20], crc32(b, 20));
}

bool decodificarDescartesCuarentenaNVS(const uint8_t* b, size_t n, EstadoPerdidas& e) {
    if (n != TAM_NVS_DESCARTES_CUARENTENA || b[0] != 'C' || b[1] != 'Q' || b[2] != 'D' || b[3] != '1') {
        return false;
    }
    if (crc32(b, 20) != leerU32(&b[20])) return false;
    e.cuarentenaDescartados = leerU32(&b[4]);
    e.descarteBoot = leerU32(&b[8]);
    e.descarteSeq = leerU32(&b[12]);
    e.descarteMotivo = (uint8_t)leerU32(&b[16]);
    return true;
}

void codificarRangoDescartesNVS(const EstadoPerdidas& e, uint8_t b[TAM_NVS_RANGO_DESCARTES]) {
    b[0] = 'C'; b[1] = 'Q'; b[2] = 'R'; b[3] = '1';
    ponerU32(&b[4], e.descarteDesdeBoot);
    ponerU32(&b[8], e.descarteDesdeSeq);
    ponerU32(&b[12], e.descarteLote);
    ponerU32(&b[16], crc32(b, 16));
}

bool decodificarRangoDescartesNVS(const uint8_t* b, size_t n, EstadoPerdidas& e) {
    if (n != TAM_NVS_RANGO_DESCARTES || b[0] != 'C' || b[1] != 'Q' || b[2] != 'R' || b[3] != '1') return false;
    if (crc32(b, 16) != leerU32(&b[16])) return false;
    e.descarteDesdeBoot = leerU32(&b[4]);
    e.descarteDesdeSeq = leerU32(&b[8]);
    e.descarteLote = leerU32(&b[12]);
    return true;
}

bool PerdidasEnClaves::cargar(EstadoPerdidas& estado) {
    EstadoPerdidas e;
    uint8_t b[TAM_NVS_PERDIDAS];
    const size_t n = _claves.leer(CLAVE_NVS_PERDIDAS, b, sizeof(b));
    _hayPer1 = decodificarPerdidasNVS(b, n, e);
    if (_hayPer1) std::memcpy(_per1, b, sizeof(_per1));

    uint8_t d[TAM_NVS_DESCARTES_CUARENTENA];
    const size_t m = _claves.leer(CLAVE_NVS_DESCARTES_CUARENTENA, d, sizeof(d));
    _hayDescartes = decodificarDescartesCuarentenaNVS(d, m, e);
    if (_hayDescartes) std::memcpy(_descartes, d, sizeof(_descartes));

    uint8_t g[TAM_NVS_RANGO_DESCARTES];
    const size_t k = _claves.leer(CLAVE_NVS_RANGO_DESCARTES, g, sizeof(g));
    _hayRango = decodificarRangoDescartesNVS(g, k, e);
    if (_hayRango) std::memcpy(_rango, g, sizeof(_rango));

    if (!_hayPer1 && !_hayDescartes) return false;
    estado = e;
    return true;
}

bool PerdidasEnClaves::guardar(const EstadoPerdidas& estado) {
    bool ok = true;
    uint8_t b[TAM_NVS_PERDIDAS];
    codificarPerdidasNVS(estado, b);
    if (!_hayPer1 || std::memcmp(b, _per1, sizeof(b)) != 0) {
        const bool escrito = _claves.escribir(CLAVE_NVS_PERDIDAS, b, sizeof(b));
        if (escrito) {
            std::memcpy(_per1, b, sizeof(b));
            _hayPer1 = true;
        }
        ok = ok && escrito;
    }
    uint8_t d[TAM_NVS_DESCARTES_CUARENTENA];
    codificarDescartesCuarentenaNVS(estado, d);
    // Sin ningún descarte aún no hace falta crear la clave.
    const bool sinDescartes = !_hayDescartes && estado.cuarentenaDescartados == 0 && estado.descarteBoot == 0 &&
                              estado.descarteSeq == 0 && estado.descarteMotivo == 0;
    if (!sinDescartes && (!_hayDescartes || std::memcmp(d, _descartes, sizeof(d)) != 0)) {
        const bool escrito = _claves.escribir(CLAVE_NVS_DESCARTES_CUARENTENA, d, sizeof(d));
        if (escrito) {
            std::memcpy(_descartes, d, sizeof(d));
            _hayDescartes = true;
        }
        ok = ok && escrito;
    }
    uint8_t g[TAM_NVS_RANGO_DESCARTES];
    codificarRangoDescartesNVS(estado, g);
    const bool sinRango = !_hayRango && estado.descarteLote == 0 && estado.descarteDesdeBoot == 0 &&
                          estado.descarteDesdeSeq == 0;
    if (!sinRango && (!_hayRango || std::memcmp(g, _rango, sizeof(g)) != 0)) {
        const bool escrito = _claves.escribir(CLAVE_NVS_RANGO_DESCARTES, g, sizeof(g));
        if (escrito) {
            std::memcpy(_rango, g, sizeof(g));
            _hayRango = true;
        }
        ok = ok && escrito;
    }
    return ok;
}

}  // namespace core
