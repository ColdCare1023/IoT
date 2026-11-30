#include "TransmisorMQTT.h"

#include "../config.h"
#include "../system/Reloj.h"
#include "../system/Watchdog.h"

TransmisorMQTT::TransmisorMQTT(MQTTManager& mqtt, const String& deviceId, core::PersistenciaSello& sello)
    : _canal(mqtt), _tx(_canal, deviceId.c_str(), sello, _errores, &baseTiempo) {}

core::Publicacion TransmisorMQTT::CanalMQTT::publicarLectura(const std::string& json) {
    alimentarWatchdog();
    switch (_mqtt.publicar(_mqtt.topicoLecturas(), json)) {
        case MQTTManager::Publicacion::Confirmada:  return core::Publicacion::Confirmada;
        case MQTTManager::Publicacion::SinPuback:   return core::Publicacion::SinPuback;
        case MQTTManager::Publicacion::SinConexion: return core::Publicacion::SinConexion;
        case MQTTManager::Publicacion::NoEnviada:
        default:                                    return core::Publicacion::NoEnviada;
    }
}

bool TransmisorMQTT::CanalMQTT::esperarAck(uint32_t bootId, uint32_t seqNo, core::EstadoAck& estado,
                                           std::string& huella, std::string& motivo) {
    return _mqtt.esperarAck(bootId, seqNo, ACK_LOGICO_TIMEOUT_MS, estado, huella, motivo);
}

void TransmisorMQTT::ErroresSerie::error(const char* etiqueta, const std::string& mensaje) {
    LOG_E(etiqueta, "%s", mensaje.c_str());
}
