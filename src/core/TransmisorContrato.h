#ifndef CORE_TRANSMISOR_CONTRATO_H
#define CORE_TRANSMISOR_CONTRATO_H

#include <cstddef>
#include <cstdint>
#include <string>

#include "Ack.h"
#include "ColaLecturas.h"
#include "Payload.h"
#include "SelloEnvio.h"
#include "Tiempo.h"

namespace core {

/// Resultado de publicar con QoS 1 (lo devuelve el canal MQTT).
enum class Publicacion {
    Confirmada,   ///< PUBACK recibido: el broker tiene el mensaje
    SinPuback,    ///< salió del nodo, pero sin PUBACK (pudo llegar al broker)
    SinConexion,  ///< la sesión cayó durante el envío
    NoEnviada,    ///< no había sesión al publicar: no salió nada
};

/// Canal MQTT de telemetría. En el nodo: MQTTManager (lwmqtt, QoS 1).
class CanalTelemetria {
public:
    virtual ~CanalTelemetria() = default;
    /// Publica en farmacias/<id>/lecturas y espera el PUBACK.
    virtual Publicacion publicarLectura(const std::string& json) = 0;
    /// Espera el acuse lógico del backend para `(bootId, seqNo)`.
    virtual bool esperarAck(uint32_t bootId, uint32_t seqNo, EstadoAck& estado, std::string& huella,
                            std::string& motivo) = 0;
    /// Acuses que llegaron antes de esperarlos (durante el publish o tarde).
    virtual MemoriaAcks& acks() = 0;
};

/// Salida de errores (LOG_E por serie en el nodo).
class RegistroErrores {
public:
    virtual ~RegistroErrores() = default;
    virtual void error(const char* etiqueta, const std::string& mensaje) = 0;
};

/**
 * Política de envío de una lectura con el contrato v1.0 (HU-05, HU-07, HU-11).
 *
 * Secuencia por registro:
 *   1. ¿Ya llegó un acuse tardío para este (boot_id, seq_no)? → se resuelve
 *      sin volver a publicar.
 *   2. Serializa el contrato v1.0 con la hora fijada en el PRIMER envío
 *      (HU-11 esc. 2, core::SelloEnvio). Si no es válido o excede el límite
 *      → se REGISTRA el error y vuelve `Invalido` (cuarentena): NUNCA se
 *      publica una estructura inválida (HU-05 esc. 3).
 *   3. Publica QoS 1 y espera el PUBACK.            ← NO libera nada
 *   4. Espera el acuse lógico del backend.          ← esto sí
 *        committed / duplicate con la huella de lo publicado → Confirmado
 *        cualquier acuse con otra huella → Fallo (IOT-008: se reintenta)
 *        rejected con la huella de lo publicado → Rechazado (cuarentena)
 *        timeout → Fallo (se conserva; el reenvío es idempotente)
 *
 * Sin Arduino: se prueba en el host con un doble del canal
 * (test/test_core/test_transmisor.cpp). network/TransmisorMQTT lo adapta.
 */
class TransmisorContrato : public Transmisor {
public:
    using FuenteBaseTiempo = BaseTiempo (*)();

    TransmisorContrato(CanalTelemetria& canal, const std::string& deviceId, PersistenciaSello& sello,
                       RegistroErrores& errores, FuenteBaseTiempo baseTiempo,
                       size_t maxBytes = PAYLOAD_MAX_BYTES);

    ResultadoEnvio enviar(const RegistroLectura& registro) override;
    std::string motivoRechazo() const override { return _motivoRechazo; }
    bool selloPublicado(uint32_t bootId, uint32_t seqNo, SelloTiempo& sello) const override;

    uint32_t pubacksSinAck() const { return _pubacksSinAck; }
    uint32_t acksConHuellaAjena() const { return _acksConHuellaAjena; }
    /// Publicaciones que salieron sin PUBACK o con la sesión caída a medias.
    uint32_t publicacionesFallidas() const { return _publicacionesFallidas; }
    uint32_t erroresSello() const { return _sello.erroresPersistencia(); }

private:
    ResultadoEnvio _desdeAck(const RegistroLectura& r, EstadoAck estado, const std::string& huella,
                             const std::string& motivo);
    void _error(const char* formato, ...);

    CanalTelemetria& _canal;
    std::string _deviceId;
    RegistroErrores& _errores;
    FuenteBaseTiempo _baseTiempo;
    size_t _maxBytes;
    MemoriaEnvios _envios;  ///< IOT-008: huellas de lo publicado
    SelloEnvio _sello;      ///< HU-11 esc. 2: hora del primer envío
    uint32_t _pubacksSinAck = 0;
    uint32_t _acksConHuellaAjena = 0;
    uint32_t _publicacionesFallidas = 0;
    std::string _motivoRechazo;
    bool _hayPublicado = false;  ///< HU-07 esc. 1: identidad y hora del último JSON publicado
    uint32_t _publicadoBoot = 0;
    uint32_t _publicadoSeq = 0;
    SelloTiempo _publicadoSello;
};

}  // namespace core

#endif  // CORE_TRANSMISOR_CONTRATO_H
