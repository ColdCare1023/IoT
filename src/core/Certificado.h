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
 * no envía el token y espera a SNTP. La secuencia entera (hora → TLS →
 * vigencia → CONNECT) es `conectarBroker`, guiada por `decidirPasoConexion`;
 * MQTTManager solo le presta el canal real (`CanalBroker`). Antes la sesión se abría y la vigencia se revisaba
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

/// HU-09 esc. 2: siguiente paso de la conexión con el broker.
enum class PasoConexion : uint8_t {
    NoIntentarSinHora,        ///< sin época válida: ni TLS ni CONNECT; se espera a SNTP
    AbrirTLS,                 ///< hay hora: handshake TLS (CA + nombre), sin CONNECT todavía
    EnviarConnect,            ///< TLS abierto y cadena vigente: sale el CONNECT con el token
    CerrarSinConnectEsperar,  ///< TLS abierto pero sin hora o vigencia sin decidir: cerrar y esperar
    RechazarFallo,            ///< vencido, aún no válido o fecha corrupta: cerrar; intento fallido
};

/// Toda la decisión de la conexión en un punto. `vigencia` solo se mira con el
/// TLS establecido. Sin época válida nunca devuelve `AbrirTLS` ni
/// `EnviarConnect`, cualquiera sea la vigencia recibida (fallo cerrado).
PasoConexion decidirPasoConexion(uint32_t epochAhora, bool tlsEstablecido, VigenciaCertificado vigencia);

/**
 * Lo que la secuencia de conexión necesita del cliente real (WiFiClientSecure
 * + lwmqtt en MQTTManager; un doble en las pruebas nativas). Sin lógica: cada
 * método hace una sola cosa.
 */
class CanalBroker {
public:
    virtual ~CanalBroker() = default;
    /// Época actual (0 si no hay SNTP en este arranque).
    virtual uint32_t epochAhora() = 0;
    /// Enfriamiento/backoff entre intentos: true si toca intentar ahora (y lo anota).
    virtual bool puedeIntentar() = 0;
    /// Solo el handshake TLS (CA + nombre del servidor). No envía nada MQTT.
    virtual bool abrirTLS() = 0;
    /// Peor vigencia de la cadena que envió el broker, evaluada en `epochAhora`.
    virtual VigenciaCertificado vigenciaCadena(uint32_t epochAhora) = 0;
    virtual void cerrarTLS() = 0;
    /// CONNECT MQTT con el token sobre el TLS ya abierto. true con CONNACK aceptado.
    virtual bool enviarConnect() = 0;
};

enum class ResultadoConexionBroker : uint8_t {
    Conectado,
    SinHora,               ///< retenido por falta de hora: no es un fallo del broker
    Enfriamiento,          ///< aún no toca reintentar
    TlsFallido,            ///< CA/hostname, timeout del handshake o red caída
    CertificadoRechazado,  ///< vigencia inválida: socket cerrado sin enviar credenciales
    ConnectRechazado,      ///< el broker no aceptó el CONNECT (credencial, sin CONNACK)
};

struct IntentoConexionBroker {
    ResultadoConexionBroker resultado = ResultadoConexionBroker::SinHora;
    VigenciaCertificado vigencia = VigenciaCertificado::SinHora;  ///< la evaluada tras el TLS
};

/// HU-09 esc. 2: secuencia completa hasta el CONNECT, guiada por
/// `decidirPasoConexion`. La época se vuelve a leer tras el handshake y la
/// misma se usa para evaluar la cadena y para decidir.
IntentoConexionBroker conectarBroker(CanalBroker& canal);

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
/// Tope mínimo de la espera. Cada aviso reinicia SNTP (`esp_sntp_restart`), que
/// cancela la consulta en curso. Una consulta al primer servidor dura, en el peor
/// caso, el retardo de arranque aleatorio (CONFIG_LWIP_SNTP_MAXIMUM_STARTUP_DELAY,
/// 5 s) + la resolución DNS (DNS_PEOR_BLOQUEO_MS, 21 s) + la espera de respuesta
/// (SNTP_RECV_TIMEOUT, 15 s) = 41 s; 60 s deja margen. Con un tope menor (o 0)
/// SNTP no llegaría a sincronizar nunca y el nodo no volvería a conectar.
constexpr uint32_t ESPERA_HORA_TOPE_MINIMO_MS = 60000u;

class EsperaHoraCertificado {
public:
    /// Un `topeMs` por debajo de `ESPERA_HORA_TOPE_MINIMO_MS` se eleva al mínimo
    /// (el firmware además lo rechaza al compilar: MQTTManager.cpp).
    explicit EsperaHoraCertificado(uint32_t topeMs)
        : _topeMs(topeMs < ESPERA_HORA_TOPE_MINIMO_MS ? ESPERA_HORA_TOPE_MINIMO_MS : topeMs) {}

    /// Se quiso conectar sin hora en `ahoraMs`. La primera llamada abre la
    /// espera. true si la espera acaba de cruzar el tope o, ya cruzado, pasó
    /// otro `topeMs` desde el último aviso.
    bool registrarSinHora(uint32_t ahoraMs);

    /// Llegó la hora: la espera termina en la última vuelta vista sin hora (el
    /// total de avisos y el tiempo retenido se conservan).
    void registrarHora();

    bool esperando() const { return _esperando; }
    bool topeSuperado() const { return _topeSuperado; }
    /// Duración de la espera en curso (0 si no hay espera).
    uint32_t esperaMs(uint32_t ahoraMs) const { return _esperando ? ahoraMs - _inicioMs : 0; }
    uint32_t topeMs() const { return _topeMs; }
    /// Avisos de tope emitidos desde el arranque.
    uint32_t avisos() const { return _avisos; }
    /// Tiempo total con el CONNECT retenido sin hora desde el arranque (esperas
    /// cerradas + la en curso). Lo usa el autodiagnóstico OTA (IOT-004).
    ///
    /// La espera en curso cuenta solo hasta la última vuelta vista sin hora, no
    /// hasta `ahoraMs`: si el WiFi cae, taskRed deja de llamar a conectar() y la
    /// espera queda abierta; ese tiempo sin red no es tiempo retenido por falta
    /// de SNTP y no debe prorrogar el plazo OTA para siempre.
    uint32_t retenidoTotalMs(uint32_t ahoraMs) const {
        (void)ahoraMs;
        return _acumuladoMs + (_esperando ? _ultimoSinHoraMs - _inicioMs : 0);
    }

private:
    uint32_t _topeMs;
    bool _esperando = false;
    bool _topeSuperado = false;
    uint32_t _inicioMs = 0;
    uint32_t _ultimoAvisoMs = 0;
    uint32_t _avisos = 0;
    uint32_t _ultimoSinHoraMs = 0;  ///< última vuelta vista sin hora (cierra la espera)
    uint32_t _acumuladoMs = 0;
};

}  // namespace core

#endif  // CORE_CERTIFICADO_H
