#ifndef CORE_ACK_H
#define CORE_ACK_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace core {

/**
 * Acuse LÓGICO del backend (HU-07) — distinto del PUBACK de MQTT.
 *
 * REGLA DE ORO DEL BUFFER
 * -----------------------
 * El PUBACK de QoS 1 solo dice que el BROKER recibió el paquete. No dice que
 * FastAPI lo validó ni que PostgreSQL hizo COMMIT. Por eso el registro local
 * NO se libera con el PUBACK: se libera solo cuando llega, por
 * `farmacias/<device_id>/ack`, un acuse con el mismo (boot_id, seq_no) y un
 * estado que implique persistencia:
 *
 *   {"device_id":"ESP32_FARMACIA_01","boot_id":42,"seq_no":1205,"status":"committed"}
 *
 *   committed  → COMMIT en PostgreSQL                → se libera
 *   duplicate  → ya existía (idempotencia HU-11)     → se libera
 *   rejected   → rechazo PERMANENTE ya auditado      → NO se borra: pasa a
 *                cuarentena en LittleFS y la cola sigue (si no, una lectura
 *                inválida bloquearía para siempre el FIFO detrás de ella).
 *
 * Por compatibilidad se aceptan también `estado` y los valores en español
 * (`commit_confirmado`, `duplicado`, `rechazado`).
 *
 * IOT-008: PRUEBA DE CONTENIDO. El acuse trae `content_sha256`, la huella de
 * los bytes exactos que el backend recibió. Solo libera si coincide con la de
 * un JSON que ESTE nodo publicó para ese (boot_id, seq_no) (`MemoriaEnvios`).
 * Un acuse sin huella no se acepta; uno con huella ajena (también un
 * `rejected`) no libera ni manda a cuarentena: el registro se conserva en la
 * FIFO y se reintenta. Un acuse falso (ACL mal puesta, broker o backend
 * comprometido) ya no basta para borrar ni apartar la única copia de una lectura.
 */

enum class EstadoAck : uint8_t { Confirmado, Duplicado, Rechazado, Desconocido };

struct AckLogico {
    std::string deviceId;
    uint32_t bootId = 0;
    uint32_t seqNo = 0;
    EstadoAck estado = EstadoAck::Desconocido;
    std::string contenidoSha256;  ///< 64 hex en minúsculas
    /// HU-07 esc. 1: motivo que da el backend. Es el campo `estado` del acuse
    /// (`payload_rechazado`, `lectura_invalida`, `conflicto_payload`,
    /// `dispositivo_no_autorizado`...; ver Backend `_publicar_ack_lectura`) o,
    /// si falta, `reason`/`motivo`. Vacío si el acuse no trae ninguno.
    std::string motivo;
};

/// Parsea el cuerpo del acuse. Devuelve false si falta algún campo o el
/// estado no se reconoce (un acuse ambiguo nunca autoriza un borrado).
bool parsearAck(const std::string& json, AckLogico& ack);

/// ¿El estado implica que la lectura quedó persistida en PostgreSQL?
inline bool ackAutorizaLiberar(EstadoAck estado) {
    return estado == EstadoAck::Confirmado || estado == EstadoAck::Duplicado;
}

/// ¿Es una huella SHA-256 en hexadecimal (64 caracteres en minúsculas)?
bool huellaValida(const std::string& huella);

/**
 * IOT-008: huellas de los JSON publicados por (boot_id, seq_no). Desde HU-11
 * esc. 2 un reintento publica los mismos bytes (la hora se fija en el primer
 * envío, `core::SelloEnvio`), así que normalmente hay una sola versión; se
 * siguen aceptando todas las que el nodo envió (p. ej. si no pudo guardar el
 * sello y reinició). Un acuse que no corresponde a ninguna no libera nada.
 */
class MemoriaEnvios {
public:
    static const size_t CAPACIDAD = 32;

    void anotar(uint32_t bootId, uint32_t seqNo, const std::string& huella);
    bool coincide(uint32_t bootId, uint32_t seqNo, const std::string& huella) const;
    void limpiar();

private:
    struct Entrada {
        uint32_t bootId = 0;
        uint32_t seqNo = 0;
        std::string huella;
        bool usada = false;
    };
    Entrada _entradas[CAPACIDAD];
    size_t _siguiente = 0;
};

/**
 * Memoria corta de acuses recibidos, indexada por (boot_id, seq_no).
 *
 * Cubre dos carreras reales:
 *   - el acuse llega DURANTE el `publish()` (lwmqtt procesa entrantes
 *     mientras espera el PUBACK), antes de que el nodo empiece a esperarlo;
 *   - el acuse llega TARDE, después del timeout: en el siguiente ciclo el
 *     registro se libera sin volver a publicarlo.
 */
class MemoriaAcks {
public:
    static const size_t CAPACIDAD = 32;

    void anotar(uint32_t bootId, uint32_t seqNo, EstadoAck estado, const std::string& huella,
                const std::string& motivo = std::string());
    bool buscar(uint32_t bootId, uint32_t seqNo, EstadoAck& estado, std::string& huella) const;
    /// Igual, y además el motivo del backend (HU-07 esc. 1).
    bool buscar(uint32_t bootId, uint32_t seqNo, EstadoAck& estado, std::string& huella,
                std::string& motivo) const;
    void olvidar(uint32_t bootId, uint32_t seqNo);
    void limpiar();

private:
    struct Entrada {
        uint32_t bootId = 0;
        uint32_t seqNo = 0;
        EstadoAck estado = EstadoAck::Desconocido;
        std::string huella;
        std::string motivo;
        bool usada = false;
    };
    Entrada _entradas[CAPACIDAD];
    size_t _siguiente = 0;
};

}  // namespace core

#endif  // CORE_ACK_H
