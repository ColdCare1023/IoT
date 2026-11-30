#ifndef CORE_CERTIFICADO_H
#define CORE_CERTIFICADO_H

#include <cstdint>

namespace core {

/**
 * HU-09 esc. 2: vigencia del certificado del broker.
 *
 * El core de Arduino-ESP32 3.3.12 compila mbedTLS sin
 * `CONFIG_MBEDTLS_HAVE_TIME_DATE`: la validación de la cadena comprueba la CA y
 * el nombre del servidor, pero NO las fechas `notBefore`/`notAfter`. Un
 * certificado vencido pasaba el handshake. El nodo lo comprueba aquí con la
 * hora SNTP, antes de enviar el CONNECT (que lleva el token).
 *
 * Sin hora fiable (`epoch` < 2024-01-01) no se puede decidir: se devuelve
 * `SinHora`. Desde el 29/11/2026 eso NO autoriza el CONNECT: sin hora el nodo
 * no envía el token y espera a SNTP (`decidirEnvioCredenciales`,
 * `EsperaHoraCertificado`). Antes la sesión se abría y la vigencia se revisaba
 * al llegar la hora: con un certificado vencido, el token ya había salido.
 */

/// Fecha UTC tal como la entrega X.509 (`mbedtls_x509_time`): mes 1–12.
struct FechaX509 {
    int anio = 0;
    int mes = 0;
    int dia = 0;
    int hora = 0;
    int minuto = 0;
    int segundo = 0;
};

enum class VigenciaCertificado : uint8_t {
    Vigente,
    SinHora,        ///< el nodo aún no tiene hora SNTP: no se puede decidir
    AunNoValido,    ///< ahora < notBefore
    Vencido,        ///< ahora > notAfter
    FechaInvalida,  ///< fecha fuera de rango o notBefore > notAfter
};

const char* nombreVigencia(VigenciaCertificado vigencia);

/// true si la fecha es una fecha civil válida (años 1950–9999, RFC 5280).
bool fechaX509Valida(const FechaX509& fecha);

/// Segundos desde 1970-01-01T00:00:00Z. Sin `timegm()`/`mktime()` (hora local
/// y estado global). La fecha debe ser válida (`fechaX509Valida`).
int64_t epochDesdeFechaX509(const FechaX509& fecha);

/// Vigencia de un certificado en `epochAhora`. El período es inclusivo en
/// ambos extremos (RFC 5280 §4.1.2.5).
VigenciaCertificado evaluarVigencia(const FechaX509& desde, const FechaX509& hasta, uint32_t epochAhora);

/// Para recorrer una cadena: devuelve la peor de las dos
/// (FechaInvalida > Vencido > AunNoValido > SinHora > Vigente).
VigenciaCertificado peorVigencia(VigenciaCertificado a, VigenciaCertificado b);

/// true si la vigencia obliga a rechazar la conexión.
bool vigenciaRechaza(VigenciaCertificado vigencia);

/// HU-09 esc. 2: qué hacer con el CONNECT MQTT (que lleva el token) una vez
/// establecido el TLS y evaluada la vigencia de la cadena del broker.
enum class EnvioCredenciales : uint8_t {
    Enviar,       ///< cadena vigente: sale el CONNECT
    EsperarHora,  ///< sin hora SNTP: se cierra el socket sin CONNECT y se espera
    Rechazar,     ///< vencido, aún no válido o fecha corrupta: intento fallido
};

/// Solo una cadena `Vigente` autoriza el CONNECT. `SinHora` no es un rechazo
/// del certificado (no cuenta como fallo del broker) pero tampoco lo acepta.
EnvioCredenciales decidirEnvioCredenciales(VigenciaCertificado vigencia);

/// true si `epochAhora` permite evaluar la vigencia (época ≥ 2024-01-01). Sin
/// ella no tiene sentido ni el handshake TLS: el CONNECT no podría salir.
bool horaPermiteEvaluarVigencia(uint32_t epochAhora);

/**
 * Espera de la hora SNTP antes del CONNECT (HU-09 esc. 2).
 *
 * El nodo no conecta sin hora: la vigencia del certificado del broker no se
 * puede comprobar y el token no sale. Mientras tanto la captura sigue y las
 * lecturas se acumulan en LittleFS. SNTP reintenta por su cuenta (lwIP); esta
 * clase solo mide la espera y marca un TOPE configurable: al cruzarlo (y luego
 * cada `topeMs`) `registrarSinHora()` devuelve true para que el llamador lo
 * registre en el log y fuerce una nueva consulta SNTP.
 *
 * Superar el tope NO abre ninguna excepción: el CONNECT sigue retenido hasta
 * que haya hora. Conectar sin poder comprobar la vigencia es justo lo que el
 * criterio prohíbe. Resta sin signo sobre `millis()`: correcta a través del
 * desbordamiento.
 */
class EsperaHoraCertificado {
public:
    explicit EsperaHoraCertificado(uint32_t topeMs) : _topeMs(topeMs) {}

    /// Se quiso conectar sin hora en `ahoraMs`. La primera llamada abre la
    /// espera. true si la espera acaba de cruzar el tope o, ya cruzado, pasó
    /// otro `topeMs` desde el último aviso.
    bool registrarSinHora(uint32_t ahoraMs);

    /// Llegó la hora: la espera termina (el total de avisos se conserva).
    void registrarHora();

    bool esperando() const { return _esperando; }
    bool topeSuperado() const { return _topeSuperado; }
    /// Duración de la espera en curso (0 si no hay espera).
    uint32_t esperaMs(uint32_t ahoraMs) const { return _esperando ? ahoraMs - _inicioMs : 0; }
    uint32_t topeMs() const { return _topeMs; }
    /// Avisos de tope emitidos desde el arranque.
    uint32_t avisos() const { return _avisos; }

private:
    uint32_t _topeMs;
    bool _esperando = false;
    bool _topeSuperado = false;
    uint32_t _inicioMs = 0;
    uint32_t _ultimoAvisoMs = 0;
    uint32_t _avisos = 0;
};

}  // namespace core

#endif  // CORE_CERTIFICADO_H
