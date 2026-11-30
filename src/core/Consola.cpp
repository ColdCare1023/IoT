#include "Consola.h"

#include "Sha256.h"

namespace core {

bool comandoModifica(const std::string& verbo) {
    // HU-07 esc. 1: `cuarentena` solo lista/exporta (ver comandoRequiereDesbloqueo).
    return !(verbo == "estado" || verbo == "rssi" || verbo == "ayuda" || verbo == "help" ||
             verbo == "desbloquear" || verbo == "bloquear" || verbo == "cuarentena");
}

bool comandoRequiereDesbloqueo(const std::string& verbo, const std::string& argumentos) {
    if (verbo == "cuarentena") return !argumentos.empty();
    return comandoModifica(verbo);
}

static bool parsearEntero(const std::string& texto, uint32_t& valor) {
    if (texto.empty() || texto.size() > 9) return false;
    uint32_t v = 0;
    for (char c : texto) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (uint32_t)(c - '0');
    }
    valor = v;
    return true;
}

bool parsearPaginaCuarentena(const std::string& argumentos, PaginaCuarentena& p) {
    p = PaginaCuarentena();
    if (argumentos.empty()) return true;
    const size_t espacio = argumentos.find(' ');
    const std::string desde = argumentos.substr(0, espacio);
    const std::string n = espacio == std::string::npos ? std::string() : argumentos.substr(espacio + 1);
    if (!parsearEntero(desde, p.desde)) return false;
    p.n = CUARENTENA_POR_PAGINA;
    if (espacio != std::string::npos && (!parsearEntero(n, p.n) || p.n == 0)) return false;
    if (p.n > CUARENTENA_MAX_POR_PAGINA) p.n = CUARENTENA_MAX_POR_PAGINA;
    p.resumen = false;
    return true;
}

bool claveServicioAceptable(const std::string& clave) {
    if (clave.size() < CLAVE_SERVICIO_MIN) return false;
    for (char c : clave) {
        if (c == ' ' || c == '\t') return false;
    }
    return true;
}

std::string huellaClaveServicio(const std::string& clave) {
    // Prefijo de dominio: la misma clave no produce la misma huella en otro uso.
    return sha256Hex(std::string("thermotrace-consola-v1:") + clave);
}

bool claveServicioCorrecta(const std::string& candidata, const std::string& huellaGuardada) {
    if (huellaGuardada.size() != 64) return false;
    return igualesTiempoConstante(huellaClaveServicio(candidata), huellaGuardada);
}

bool cambioDeviceIdPermitido(const std::string& actual, const std::string& nuevo, uint32_t pendientes,
                             bool forzar) {
    return forzar || pendientes == 0 || nuevo == actual;
}

bool FrenoIntentos::puedeIntentar(uint32_t ahoraMs) const {
    if (_fallos < MAX_INTENTOS) return true;
    return (uint32_t)(ahoraMs - _ultimoFalloMs) >= ESPERA_MS;  // tolera el desborde de millis()
}

void FrenoIntentos::registrarFallo(uint32_t ahoraMs) {
    ++_fallos;
    _ultimoFalloMs = ahoraMs;
}

void FrenoIntentos::registrarAcierto() { _fallos = 0; }

bool EstadoConsola::bloqueada(bool aprovisionado, bool hayClaveServicio, uint32_t ahoraMs) const {
    if (!aprovisionado || !hayClaveServicio) return false;
    if (!_desbloqueada) return true;
    return (uint32_t)(ahoraMs - _desdeMs) >= VENTANA_MS;
}

void EstadoConsola::desbloquear(uint32_t ahoraMs) {
    _desbloqueada = true;
    _desdeMs = ahoraMs;
}

void EstadoConsola::bloquear() { _desbloqueada = false; }

}  // namespace core
