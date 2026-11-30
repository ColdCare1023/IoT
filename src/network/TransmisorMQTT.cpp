#include "TransmisorMQTT.h"

#include "../config.h"
#include "../core/Payload.h"
#include "../core/Sha256.h"
#include "../system/Reloj.h"
#include "../system/Watchdog.h"

TransmisorMQTT::TransmisorMQTT(MQTTManager& mqtt, const String& deviceId, core::PersistenciaSello& sello)
    : _mqtt(mqtt), _deviceId(deviceId.c_str()), _sello(sello) {}

core::ResultadoEnvio TransmisorMQTT::_desdeAck(const core::RegistroLectura& r, core::EstadoAck estado,
                                               const std::string& huella, const std::string& motivo) {
    const bool coincide = _envios.coincide(r.bootId, r.seqNo, huella);
    const core::ResultadoEnvio resultado = core::resultadoDeAck(estado, coincide);
    // HU-07 esc. 1: el motivo del backend viaja a la cuarentena con el registro.
    if (resultado == core::ResultadoEnvio::Rechazado) {
        _motivoRechazo = motivo.empty() ? std::string("rejected") : motivo;
    }
    if (!coincide && (core::ackAutorizaLiberar(estado) || estado == core::EstadoAck::Rechazado)) {
        _acksConHuellaAjena++;  // IOT-008
        LOG_E("Tx", "Acuse boot=%lu seq=%lu con huella que no corresponde a lo publicado: se conserva en "
                    "la FIFO y se reintenta.", (unsigned long)r.bootId, (unsigned long)r.seqNo);
    }
    return resultado;
}

core::ResultadoEnvio TransmisorMQTT::enviar(const core::RegistroLectura& r) {
    core::EstadoAck estado;
    std::string huella, motivo;
    _motivoRechazo.clear();
    if (_mqtt.acks().buscar(r.bootId, r.seqNo, estado, huella, motivo)) {
        _mqtt.acks().olvidar(r.bootId, r.seqNo);
        return _desdeAck(r, estado, huella, motivo);
    }

    // HU-11 esc. 2: la hora se fija en el primer envío (y se guarda antes de
    // publicar); los reintentos, también tras un reinicio, salen idénticos.
    const uint32_t erroresSello = _sello.erroresPersistencia();
    const core::SelloTiempo sello = _sello.obtener(r, baseTiempo());
    const std::string json = core::serializarTelemetria(r, _deviceId, sello);
    if (_sello.erroresPersistencia() != erroresSello) {
        LOG_E("Tx", "No se pudo guardar el sello de hora de boot=%lu seq=%lu: tras un reinicio podria "
                    "reenviarse con otra hora.", (unsigned long)r.bootId, (unsigned long)r.seqNo);
    }
    if (json.empty()) {
        core::validarRegistro(r, motivo);
        if (motivo.empty()) motivo = "payload_excede_tamano";  // válido pero > 768 B
        LOG_E("Tx", "Registro boot=%lu seq=%lu no cumple el contrato (%s): a cuarentena.",
              (unsigned long)r.bootId, (unsigned long)r.seqNo, motivo.c_str());
        _motivoRechazo = motivo;
        return core::ResultadoEnvio::Invalido;
    }

    // IOT-008: la huella se anota ANTES de publicar: el acuse puede llegar
    // mientras lwmqtt espera el PUBACK.
    _envios.anotar(r.bootId, r.seqNo, core::sha256Hex(json));
    _hayPublicado = true;  // HU-07 esc. 1: con esta hora irá a cuarentena si se rechaza
    _publicadoBoot = r.bootId;
    _publicadoSeq = r.seqNo;
    _publicadoSello = sello;
    alimentarWatchdog();
    switch (_mqtt.publicar(_mqtt.topicoLecturas(), json)) {
        case MQTTManager::Publicacion::NoEnviada:
            // HU-11 esc. 2: no salió nada del nodo; un sello recién creado no
            // fija la hora (el siguiente intento puede ya retrofecharla).
            _sello.anularSiNoSalio(r);
            return core::ResultadoEnvio::SinConexion;
        case MQTTManager::Publicacion::SinConexion: return core::ResultadoEnvio::SinConexion;
        case MQTTManager::Publicacion::SinPuback:   return core::ResultadoEnvio::Fallo;
        case MQTTManager::Publicacion::Confirmada:  break;
    }

    // PUBACK recibido = el BROKER tiene el mensaje. Todavía no se libera nada.
    if (!_mqtt.esperarAck(r.bootId, r.seqNo, ACK_LOGICO_TIMEOUT_MS, estado, huella, motivo)) {
        _pubacksSinAck++;
        LOG_E("Tx", "PUBACK si, acuse logico no (boot=%lu seq=%lu): se conserva en LittleFS.",
              (unsigned long)r.bootId, (unsigned long)r.seqNo);
        return core::ResultadoEnvio::Fallo;
    }
    return _desdeAck(r, estado, huella, motivo);
}
