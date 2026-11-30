/**
 * HU-05 esc. 3 / HU-07 esc. 1: el transmisor del contrato v1.0 con un doble
 * de MQTT. Antes la secuencia vivía en network/TransmisorMQTT.cpp (Arduino) y
 * su LOG_E no tenía prueba propia; ahora es core::TransmisorContrato y el nodo
 * solo aporta el canal MQTT real y la salida por serie.
 */
#include <unity.h>

#include <string>
#include <vector>

#include "core/Payload.h"
#include "core/Sha256.h"
#include "core/TransmisorContrato.h"

namespace {

const char* const DEVICE = "ESP32_FARMACIA_01";

/// Doble del canal MQTT: guion de publicación y de acuse, y registro de lo
/// que se intentó publicar.
class CanalDoble : public core::CanalTelemetria {
public:
    core::Publicacion resultado = core::Publicacion::Confirmada;
    bool hayAck = true;
    core::EstadoAck estadoAck = core::EstadoAck::Confirmado;
    std::string motivoAck;
    bool huellaAjena = false;
    std::vector<std::string> publicados;
    int esperas = 0;
    core::MemoriaAcks memoria;

    core::Publicacion publicarLectura(const std::string& json) override {
        publicados.push_back(json);
        return resultado;
    }
    bool esperarAck(uint32_t, uint32_t, core::EstadoAck& estado, std::string& huella,
                    std::string& motivo) override {
        esperas++;
        if (!hayAck || publicados.empty()) return false;
        estado = estadoAck;
        huella = huellaAjena ? std::string(64, '0') : core::sha256Hex(publicados.back());
        motivo = motivoAck;
        return true;
    }
    core::MemoriaAcks& acks() override { return memoria; }
};

class ErroresDoble : public core::RegistroErrores {
public:
    std::vector<std::string> lineas;
    void error(const char* etiqueta, const std::string& mensaje) override {
        lineas.push_back(std::string(etiqueta) + ": " + mensaje);
    }
    bool alguna(const char* texto) const {
        for (const auto& l : lineas) {
            if (l.find(texto) != std::string::npos) return true;
        }
        return false;
    }
};

class SelloMemoria : public core::PersistenciaSello {
public:
    bool fallar = false;
    bool cargar(uint8_t[core::TAM_SELLO_ENVIO]) override { return false; }
    bool guardar(const uint8_t[core::TAM_SELLO_ENVIO]) override { return !fallar; }
};

core::BaseTiempo sinBase() { return core::BaseTiempo(); }

core::RegistroLectura registroValido() {
    core::RegistroLectura r;
    r.bootId = 42;
    r.seqNo = 1205;
    r.capturadoEpoch = 1793131200;
    r.uptimeS = 36000;
    r.poner(core::BANDERA_TIEMPO_SNTP, true);
    core::fijarDS18B20(r, core::LecturaSensor::ok(4.25f));
    core::LecturaSHT31 sht;
    sht.temperatura = core::LecturaSensor::ok(21.10f);
    sht.humedad = core::LecturaSensor::ok(58.5f);
    core::fijarSHT31(r, sht);
    r.poner(core::BANDERA_MC38_INSTALADO, true);
    r.fwMayor = 1;
    r.fwMenor = 2;
    return r;
}

struct Banco {
    CanalDoble canal;
    ErroresDoble errores;
    SelloMemoria sello;
    core::TransmisorContrato tx;
    explicit Banco(size_t maxBytes = core::PAYLOAD_MAX_BYTES)
        : tx(canal, DEVICE, sello, errores, &sinBase, maxBytes) {}
};

}  // namespace

/// HU-05 esc. 3: un registro que no cumple el esquema registra el error
/// (LOG_E) y NO se publica: no llega nada al canal MQTT.
void test_transmisor_registro_invalido_se_registra_y_no_se_publica(void) {
    Banco b;
    core::RegistroLectura r = registroValido();
    r.falloDs = core::FalloSensor::ErrorCrc;  // valor presente pero marcado con falla

    TEST_ASSERT_TRUE(b.tx.enviar(r) == core::ResultadoEnvio::Invalido);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)b.canal.publicados.size());
    TEST_ASSERT_EQUAL_INT(0, b.canal.esperas);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)b.errores.lineas.size());
    TEST_ASSERT_TRUE(b.errores.alguna("no cumple el contrato"));
    TEST_ASSERT_TRUE(b.errores.alguna("seq=1205"));
    TEST_ASSERT_FALSE(b.tx.motivoRechazo().empty());
    TEST_ASSERT_TRUE(b.errores.alguna(b.tx.motivoRechazo().c_str()));
    core::SelloTiempo s;
    TEST_ASSERT_FALSE(b.tx.selloPublicado(r.bootId, r.seqNo, s));
}

/// HU-05 esc. 3: válido pero mayor que el límite del cliente MQTT: se registra
/// como `payload_excede_tamano` y no se publica una estructura truncada.
void test_transmisor_payload_que_excede_el_limite_no_se_publica(void) {
    Banco b(64);  // límite menor que cualquier telemetría válida
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::Invalido);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)b.canal.publicados.size());
    TEST_ASSERT_EQUAL_STRING("payload_excede_tamano", b.tx.motivoRechazo().c_str());
    TEST_ASSERT_TRUE(b.errores.alguna("payload_excede_tamano"));
}

/// Publicación fallida (sin PUBACK): se conserva (Fallo) y queda registrada.
void test_transmisor_sin_puback_es_fallo_y_se_registra(void) {
    Banco b;
    b.canal.resultado = core::Publicacion::SinPuback;
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::Fallo);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)b.canal.publicados.size());
    TEST_ASSERT_EQUAL_INT(0, b.canal.esperas);  // sin PUBACK no se espera el acuse
    TEST_ASSERT_EQUAL_UINT32(1, b.tx.publicacionesFallidas());
    TEST_ASSERT_TRUE(b.errores.alguna("sin PUBACK"));
}

/// Sin sesión MQTT no sale nada: SinConexion, sin acuse y sin error ruidoso.
void test_transmisor_sin_sesion_es_sin_conexion(void) {
    Banco b;
    b.canal.resultado = core::Publicacion::NoEnviada;
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::SinConexion);
    TEST_ASSERT_EQUAL_INT(0, b.canal.esperas);
    b.canal.resultado = core::Publicacion::SinConexion;
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::SinConexion);
}

/// HU-07 esc. 1: el PUBACK solo no libera; sin acuse lógico es Fallo y se
/// registra el error.
void test_transmisor_puback_sin_acuse_logico_es_fallo(void) {
    Banco b;
    b.canal.hayAck = false;
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::Fallo);
    TEST_ASSERT_EQUAL_UINT32(1, b.tx.pubacksSinAck());
    TEST_ASSERT_TRUE(b.errores.alguna("acuse logico no"));
}

/// Flujo normal: committed con la huella de lo publicado libera; sin errores.
void test_transmisor_committed_confirma_sin_errores(void) {
    Banco b;
    const core::RegistroLectura r = registroValido();
    TEST_ASSERT_TRUE(b.tx.enviar(r) == core::ResultadoEnvio::Confirmado);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)b.canal.publicados.size());
    TEST_ASSERT_EQUAL_STRING(core::serializarTelemetria(r, DEVICE, core::BaseTiempo()).c_str(),
                             b.canal.publicados[0].c_str());
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)b.errores.lineas.size());
}

/// HU-07 esc. 1: rejected con la huella de lo publicado → Rechazado con el
/// motivo del backend y la hora con que salió.
void test_transmisor_rejected_lleva_el_motivo_del_backend(void) {
    Banco b;
    b.canal.estadoAck = core::EstadoAck::Rechazado;
    b.canal.motivoAck = "rejected:payload_too_large";
    const core::RegistroLectura r = registroValido();
    TEST_ASSERT_TRUE(b.tx.enviar(r) == core::ResultadoEnvio::Rechazado);
    TEST_ASSERT_EQUAL_STRING("rejected:payload_too_large", b.tx.motivoRechazo().c_str());
    core::SelloTiempo s;
    TEST_ASSERT_TRUE(b.tx.selloPublicado(r.bootId, r.seqNo, s));
    TEST_ASSERT_EQUAL_UINT32(r.capturadoEpoch, s.epoch);
}

/// IOT-008: un acuse con huella ajena no decide nada (Fallo) y se registra.
void test_transmisor_acuse_con_huella_ajena_se_registra(void) {
    Banco b;
    b.canal.huellaAjena = true;
    TEST_ASSERT_TRUE(b.tx.enviar(registroValido()) == core::ResultadoEnvio::Fallo);
    TEST_ASSERT_EQUAL_UINT32(1, b.tx.acksConHuellaAjena());
    TEST_ASSERT_TRUE(b.errores.alguna("huella"));
}

/// Acuse tardío ya en memoria: se resuelve sin volver a publicar.
void test_transmisor_acuse_tardio_no_republica(void) {
    Banco b;
    const core::RegistroLectura r = registroValido();
    b.canal.hayAck = false;
    TEST_ASSERT_TRUE(b.tx.enviar(r) == core::ResultadoEnvio::Fallo);
    const std::string huella = core::sha256Hex(b.canal.publicados.back());
    b.canal.memoria.anotar(r.bootId, r.seqNo, core::EstadoAck::Duplicado, huella);
    TEST_ASSERT_TRUE(b.tx.enviar(r) == core::ResultadoEnvio::Confirmado);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)b.canal.publicados.size());
}

void run_tests_transmisor(void) {
    RUN_TEST(test_transmisor_registro_invalido_se_registra_y_no_se_publica);
    RUN_TEST(test_transmisor_payload_que_excede_el_limite_no_se_publica);
    RUN_TEST(test_transmisor_sin_puback_es_fallo_y_se_registra);
    RUN_TEST(test_transmisor_sin_sesion_es_sin_conexion);
    RUN_TEST(test_transmisor_puback_sin_acuse_logico_es_fallo);
    RUN_TEST(test_transmisor_committed_confirma_sin_errores);
    RUN_TEST(test_transmisor_rejected_lleva_el_motivo_del_backend);
    RUN_TEST(test_transmisor_acuse_con_huella_ajena_se_registra);
    RUN_TEST(test_transmisor_acuse_tardio_no_republica);
}
