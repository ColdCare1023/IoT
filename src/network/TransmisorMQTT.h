#ifndef TRANSMISOR_MQTT_H
#define TRANSMISOR_MQTT_H

#include <Arduino.h>

#include "../core/TransmisorContrato.h"
#include "MQTTManager.h"

/**
 * Adaptador entre la política de envío (`core::TransmisorContrato`) y el
 * nodo: el canal MQTT real (MQTTManager, QoS 1), la salida de errores por
 * serie (LOG_E) y la base de tiempo del reloj.
 *
 * La secuencia (acuse tardío, sello de hora, validación sin publicar lo
 * inválido, PUBACK y acuse lógico) vive en core y se prueba en el host con un
 * doble de MQTT (test/test_core/test_transmisor.cpp, HU-05 esc. 3).
 */
class TransmisorMQTT : public core::Transmisor {
public:
    TransmisorMQTT(MQTTManager& mqtt, const String& deviceId, core::PersistenciaSello& sello);
    core::ResultadoEnvio enviar(const core::RegistroLectura& registro) override { return _tx.enviar(registro); }
    std::string motivoRechazo() const override { return _tx.motivoRechazo(); }
    bool selloPublicado(uint32_t bootId, uint32_t seqNo, core::SelloTiempo& sello) const override {
        return _tx.selloPublicado(bootId, seqNo, sello);
    }

    uint32_t pubacksSinAck() const { return _tx.pubacksSinAck(); }
    uint32_t acksConHuellaAjena() const { return _tx.acksConHuellaAjena(); }
    uint32_t publicacionesFallidas() const { return _tx.publicacionesFallidas(); }
    uint32_t erroresSello() const { return _tx.erroresSello(); }

private:
    class CanalMQTT : public core::CanalTelemetria {
    public:
        explicit CanalMQTT(MQTTManager& mqtt) : _mqtt(mqtt) {}
        core::Publicacion publicarLectura(const std::string& json) override;
        bool esperarAck(uint32_t bootId, uint32_t seqNo, core::EstadoAck& estado, std::string& huella,
                        std::string& motivo) override;
        core::MemoriaAcks& acks() override { return _mqtt.acks(); }

    private:
        MQTTManager& _mqtt;
    };

    class ErroresSerie : public core::RegistroErrores {
    public:
        void error(const char* etiqueta, const std::string& mensaje) override;
    };

    CanalMQTT _canal;
    ErroresSerie _errores;
    core::TransmisorContrato _tx;
};

#endif  // TRANSMISOR_MQTT_H
