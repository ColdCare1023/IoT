#include "TransmisorContrato.h"

#include <cstdarg>
#include <cstdio>

#include "Sha256.h"

namespace core {

TransmisorContrato::TransmisorContrato(CanalTelemetria& canal, const std::string& deviceId,
                                       PersistenciaSello& sello, RegistroErrores& errores,
                                       FuenteBaseTiempo baseTiempo, size_t maxBytes)
    : _canal(canal),
      _deviceId(deviceId),
      _errores(errores),
      _baseTiempo(baseTiempo),
      _maxBytes(maxBytes),
      _sello(sello) {}

void TransmisorContrato::_error(const char* formato, ...) {
    char linea[200];
    va_list args;
    va_start(args, formato);
    vsnprintf(linea, sizeof(linea), formato, args);
    va_end(args);
    _errores.error("Tx", linea);
}

bool TransmisorContrato::selloPublicado(uint32_t bootId, uint32_t seqNo, SelloTiempo& sello) const {
    if (!_hayPublicado || _publicadoBoot != bootId || _publicadoSeq != seqNo) return false;
    sello = _publicadoSello;
    return true;
}

ResultadoEnvio TransmisorContrato::_desdeAck(const RegistroLectura& r, EstadoAck estado, const std::string& huella,
                                             const std::string& motivo) {
    const bool coincide = _envios.coincide(r.bootId, r.seqNo, huella);
    const ResultadoEnvio resultado = resultadoDeAck(estado, coincide);
    // HU-07 esc. 1: el motivo del backend viaja a la cuarentena con el registro.
    if (resultado == ResultadoEnvio::Rechazado) {
        _motivoRechazo = motivo.empty() ? std::string("rejected") : motivo;
    }
    if (!coincide && (ackAutorizaLiberar(estado) || estado == EstadoAck::Rechazado)) {
        _acksConHuellaAjena++;  // IOT-008
        _error("Acuse boot=%lu seq=%lu con huella que no corresponde a lo publicado: se conserva en "
               "la FIFO y se reintenta.",
               (unsigned long)r.bootId, (unsigned long)r.seqNo);
    }
    return resultado;
}

ResultadoEnvio TransmisorContrato::enviar(const RegistroLectura& r) {
    EstadoAck estado;
    std::string huella, motivo;
    _motivoRechazo.clear();
    if (_canal.acks().buscar(r.bootId, r.seqNo, estado, huella, motivo)) {
        _canal.acks().olvidar(r.bootId, r.seqNo);
        return _desdeAck(r, estado, huella, motivo);
    }

    // HU-11 esc. 2: la hora se fija en el primer envío (y se guarda antes de
    // publicar); los reintentos, también tras un reinicio, salen idénticos.
    const uint32_t erroresSello = _sello.erroresPersistencia();
    const BaseTiempo base = _baseTiempo != nullptr ? _baseTiempo() : BaseTiempo();
    const SelloTiempo sello = _sello.obtener(r, base);
    const std::string json = serializarTelemetria(r, _deviceId, sello, _maxBytes);
    if (_sello.erroresPersistencia() != erroresSello) {
        _error("No se pudo guardar el sello de hora de boot=%lu seq=%lu: tras un reinicio podria "
               "reenviarse con otra hora.",
               (unsigned long)r.bootId, (unsigned long)r.seqNo);
    }
    if (json.empty()) {
        // HU-05 esc. 3: se registra el error y no se publica nada.
        validarRegistro(r, motivo);
        if (motivo.empty()) motivo = "payload_excede_tamano";  // válido pero > límite
        _error("Registro boot=%lu seq=%lu no cumple el contrato (%s): a cuarentena, no se publica.",
               (unsigned long)r.bootId, (unsigned long)r.seqNo, motivo.c_str());
        _motivoRechazo = motivo;
        return ResultadoEnvio::Invalido;
    }

    // IOT-008: la huella se anota ANTES de publicar: el acuse puede llegar
    // mientras lwmqtt espera el PUBACK.
    _envios.anotar(r.bootId, r.seqNo, sha256Hex(json));
    _hayPublicado = true;  // HU-07 esc. 1: con esta hora irá a cuarentena si se rechaza
    _publicadoBoot = r.bootId;
    _publicadoSeq = r.seqNo;
    _publicadoSello = sello;
    switch (_canal.publicarLectura(json)) {
        case Publicacion::NoEnviada:
            // HU-11 esc. 2: no salió nada del nodo; un sello recién creado no
            // fija la hora (el siguiente intento puede ya retrofecharla).
            _sello.anularSiNoSalio(r);
            return ResultadoEnvio::SinConexion;
        case Publicacion::SinConexion:
            _publicacionesFallidas++;
            _error("Publicacion boot=%lu seq=%lu interrumpida (sesion caida): se conserva en LittleFS.",
                   (unsigned long)r.bootId, (unsigned long)r.seqNo);
            return ResultadoEnvio::SinConexion;
        case Publicacion::SinPuback:
            _publicacionesFallidas++;
            _error("Publicacion boot=%lu seq=%lu sin PUBACK: se conserva en LittleFS y se reintenta.",
                   (unsigned long)r.bootId, (unsigned long)r.seqNo);
            return ResultadoEnvio::Fallo;
        case Publicacion::Confirmada:
            break;
    }

    // PUBACK recibido = el BROKER tiene el mensaje. Todavía no se libera nada.
    if (!_canal.esperarAck(r.bootId, r.seqNo, estado, huella, motivo)) {
        _pubacksSinAck++;
        _error("PUBACK si, acuse logico no (boot=%lu seq=%lu): se conserva en LittleFS.",
               (unsigned long)r.bootId, (unsigned long)r.seqNo);
        return ResultadoEnvio::Fallo;
    }
    return _desdeAck(r, estado, huella, motivo);
}

}  // namespace core
