#ifndef TRANSMISOR_MQTT_H
#define TRANSMISOR_MQTT_H

#include <Arduino.h>

#include "../core/ColaLecturas.h"
#include "../core/SelloEnvio.h"
#include "MQTTManager.h"

/**
 * Adaptador entre la política de drenaje (`core::drenar`) y MQTT.
 *
 * Secuencia por registro (HU-07, HU-11):
 *   1. ¿Ya llegó un acuse tardío para este (boot_id, seq_no)? → se resuelve
 *      sin volver a publicar.
 *   2. Serializa el contrato v1.0 con la hora fijada en el PRIMER envío
 *      (HU-11 esc. 2: cada reintento publica los mismos bytes; ver
 *      core::SelloEnvio). Si no es válido → Invalido (cuarentena, NUNCA se
 *      publica una estructura inválida — HU-05 esc. 3).
 *   3. Publica QoS 1 y espera el PUBACK.            ← NO libera nada
 *   4. Espera el acuse lógico del backend.          ← esto sí
 *        committed / duplicate con la huella de lo publicado → Confirmado
 *        committed / duplicate / rejected con otra huella → Fallo (IOT-008:
 *                                se conserva y se reintenta)
 *        rejected con la huella de lo publicado → Rechazado (cuarentena)
 *        timeout               → Fallo (se conserva; el reenvío es idempotente)
 */
class TransmisorMQTT : public core::Transmisor {
public:
    TransmisorMQTT(MQTTManager& mqtt, const String& deviceId, core::PersistenciaSello& sello);
    core::ResultadoEnvio enviar(const core::RegistroLectura& registro) override;
    /// HU-07 esc. 1: motivo del backend (o del validador) del último rechazo.
    std::string motivoRechazo() const override { return _motivoRechazo; }
    /// HU-07 esc. 1: hora del último JSON publicado, si era de `(bootId, seqNo)`.
    bool selloPublicado(uint32_t bootId, uint32_t seqNo, core::SelloTiempo& sello) const override {
        if (!_hayPublicado || _publicadoBoot != bootId || _publicadoSeq != seqNo) return false;
        sello = _publicadoSello;
        return true;
    }

    uint32_t pubacksSinAck() const { return _pubacksSinAck; }

    uint32_t acksConHuellaAjena() const { return _acksConHuellaAjena; }
    uint32_t erroresSello() const { return _sello.erroresPersistencia(); }

private:
    core::ResultadoEnvio _desdeAck(const core::RegistroLectura& r, core::EstadoAck estado,
                                   const std::string& huella, const std::string& motivo);
    MQTTManager& _mqtt;
    std::string _deviceId;
    core::MemoriaEnvios _envios;  ///< IOT-008: huellas de lo publicado
    core::SelloEnvio _sello;      ///< HU-11 esc. 2: hora del primer envío
    uint32_t _pubacksSinAck = 0;
    uint32_t _acksConHuellaAjena = 0;
    std::string _motivoRechazo;
    bool _hayPublicado = false;  ///< HU-07 esc. 1: identidad y hora del último JSON publicado
    uint32_t _publicadoBoot = 0;
    uint32_t _publicadoSeq = 0;
    core::SelloTiempo _publicadoSello;
};

#endif  // TRANSMISOR_MQTT_H
