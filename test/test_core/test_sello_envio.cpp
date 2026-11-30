/**
 * HU-11 esc. 2: un reintento conserva la identidad (device_id + boot_id +
 * seq_no) y el MISMO payload. `captured_at`/`time_quality` se fijan en el
 * primer envío (`core::SelloEnvio`) y se reutilizan en todos los reintentos,
 * aunque entre medias llegue SNTP, se resincronice el reloj o el nodo reinicie.
 */
#include <unity.h>

#include <cstring>
#include <string>

#include "core/Payload.h"
#include "core/Registro.h"
#include "core/SelloEnvio.h"
#include "core/Tiempo.h"

static const std::string DEVICE = "ESP32_FARMACIA_01";
static const uint32_t EPOCH_EJEMPLO = 1790350200u;  // 2026-09-25T15:30:00Z

/// Persistencia en memoria (en el nodo es /tt/sello.bin en LittleFS).
class SelloMemoria : public core::PersistenciaSello {
public:
    uint8_t datos[core::TAM_SELLO_ENVIO] = {0};
    bool hay = false;
    bool fallarEscritura = false;
    int escrituras = 0;
    bool cargar(uint8_t salida[core::TAM_SELLO_ENVIO]) override {
        if (!hay) return false;
        std::memcpy(salida, datos, core::TAM_SELLO_ENVIO);
        return true;
    }
    bool guardar(const uint8_t entrada[core::TAM_SELLO_ENVIO]) override {
        escrituras++;
        if (fallarEscritura) return false;
        std::memcpy(datos, entrada, core::TAM_SELLO_ENVIO);
        hay = true;
        return true;
    }
};

/// Lectura capturada SIN hora SNTP en el arranque 42, a los 100 s de uptime.
static core::RegistroLectura registroSinHora(uint32_t seq = 1205) {
    core::RegistroLectura r;
    r.bootId = 42;
    r.seqNo = seq;
    r.uptimeS = 100;
    r.capturadoEpoch = 0;
    core::fijarDS18B20(r, core::LecturaSensor::ok(4.25f));
    core::LecturaSHT31 sht;
    sht.temperatura = core::LecturaSensor::ok(21.10f);
    sht.humedad = core::LecturaSensor::ok(58.5f);
    core::fijarSHT31(r, sht);
    r.fwMayor = 1;
    r.fwMenor = 2;
    r.fwParche = 3;
    return r;
}

static std::string publicar(core::SelloEnvio& sello, const core::RegistroLectura& r, const core::BaseTiempo& base) {
    return core::serializarTelemetria(r, DEVICE, sello.obtener(r, base));
}

/// La brecha: sin sello, el mismo registro serializado antes y después de
/// SNTP da bytes distintos (unsynced → sntp_backfilled). Con el sello del
/// primer envío, el reintento publica exactamente los mismos bytes.
void test_reintento_tras_sincronizar_publica_los_mismos_bytes(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo sinHora;
    core::BaseTiempo conHora;
    conHora.fijar(42, EPOCH_EJEMPLO, 400);
    TEST_ASSERT_TRUE(core::serializarTelemetria(r, DEVICE, sinHora) !=
                     core::serializarTelemetria(r, DEVICE, conHora));

    SelloMemoria p;
    core::SelloEnvio sello(p);
    const std::string primero = publicar(sello, r, sinHora);
    const std::string reintento = publicar(sello, r, conHora);
    TEST_ASSERT_FALSE(primero.empty());
    TEST_ASSERT_EQUAL_STRING(primero.c_str(), reintento.c_str());
    TEST_ASSERT_TRUE(primero.find("\"captured_at\":null") != std::string::npos);
    TEST_ASSERT_TRUE(primero.find("\"time_quality\":\"unsynced\"") != std::string::npos);
}

/// Un retrofechado sobrevive al reinicio: en el arranque siguiente la base ya
/// no es comparable y, sin sello, saldría `unsynced`.
void test_reintento_tras_reiniciar_conserva_el_retrofechado(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo base42;
    base42.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    std::string primero;
    {
        core::SelloEnvio sello(p);
        primero = publicar(sello, r, base42);
    }
    TEST_ASSERT_TRUE(primero.find("\"time_quality\":\"sntp_backfilled\"") != std::string::npos);
    TEST_ASSERT_TRUE(primero.find("\"captured_at\":\"2026-09-25T15:25:00Z\"") != std::string::npos);

    core::BaseTiempo base43;
    base43.fijar(43, EPOCH_EJEMPLO + 3600, 20);
    core::SelloEnvio trasReinicio(p);
    TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(trasReinicio, r, base43).c_str());
}

/// Una resincronización dentro de la tolerancia (IOT-007) mueve la base unos
/// segundos: el captured_at retrofechado ya publicado no cambia.
void test_resincronizacion_no_mueve_el_captured_at_publicado(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo base;
    base.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    core::SelloEnvio sello(p);
    const std::string primero = publicar(sello, r, base);
    base.fijar(42, EPOCH_EJEMPLO + 60, 400);
    TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(sello, r, base).c_str());
}

/// Con hora SNTP en la captura el resultado no depende de la base: no se
/// escribe nada en flash y coincide con la serialización directa.
void test_lectura_con_hora_sntp_no_escribe_sello(void) {
    core::RegistroLectura r = registroSinHora();
    r.capturadoEpoch = EPOCH_EJEMPLO;
    r.poner(core::BANDERA_TIEMPO_SNTP, true);
    core::BaseTiempo base;
    base.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    core::SelloEnvio sello(p);
    TEST_ASSERT_EQUAL_STRING(core::serializarTelemetria(r, DEVICE, base).c_str(),
                             publicar(sello, r, base).c_str());
    TEST_ASSERT_EQUAL_INT(0, p.escrituras);
}

/// El sello es de UN registro: el de otro (boot_id, seq_no) o uno dañado no
/// se reutilizan; se resuelve con la base vigente.
void test_sello_ajeno_o_danado_no_se_reutiliza(void) {
    core::BaseTiempo sinHora;
    core::BaseTiempo conHora;
    conHora.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    {
        core::SelloEnvio sello(p);
        publicar(sello, registroSinHora(5), sinHora);  // queda sellado unsynced
    }
    core::SelloEnvio otro(p);
    const std::string seis = publicar(otro, registroSinHora(6), conHora);
    TEST_ASSERT_TRUE(seis.find("\"time_quality\":\"sntp_backfilled\"") != std::string::npos);

    p.datos[10] ^= 0xFF;  // el sello del 6, dañado en flash
    core::SelloEnvio danado(p);
    const std::string seisOtraVez = publicar(danado, registroSinHora(6), sinHora);
    TEST_ASSERT_TRUE(seisOtraVez.find("\"time_quality\":\"unsynced\"") != std::string::npos);
}

/// Si la flash no acepta el sello se cuenta y se publica igual; dentro del
/// mismo arranque los reintentos siguen saliendo idénticos (copia en RAM).
void test_fallo_al_guardar_el_sello_se_cuenta(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo sinHora;
    core::BaseTiempo conHora;
    conHora.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    p.fallarEscritura = true;
    core::SelloEnvio sello(p);
    const std::string primero = publicar(sello, r, sinHora);
    TEST_ASSERT_EQUAL_UINT32(1, sello.erroresPersistencia());
    TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(sello, r, conHora).c_str());
}

/// Si la publicación ni siquiera se intentó (sin sesión MQTT al publicar), el
/// mensaje no salió del nodo y no hay "primer envío" que respetar: el sello
/// recién creado se anula, también en flash, y la lectura conserva su
/// retrofechado SNTP en el siguiente intento, aunque el nodo reinicie.
void test_sello_se_anula_si_no_se_llego_a_publicar(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo sinHora;
    core::BaseTiempo conHora;
    conHora.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    {
        core::SelloEnvio sello(p);
        const std::string noSalio = publicar(sello, r, sinHora);
        TEST_ASSERT_TRUE(noSalio.find("\"time_quality\":\"unsynced\"") != std::string::npos);
        sello.anularSiNoSalio(r);
        const std::string primero = publicar(sello, r, conHora);
        TEST_ASSERT_TRUE(primero.find("\"time_quality\":\"sntp_backfilled\"") != std::string::npos);
        sello.anularSiNoSalio(r);  // tampoco salió
    }
    core::SelloEnvio trasReinicio(p);
    const std::string tras = publicar(trasReinicio, r, conHora);
    TEST_ASSERT_TRUE(tras.find("\"time_quality\":\"sntp_backfilled\"") != std::string::npos);
}

/// Un sello que ya salió en un intento anterior NO se anula aunque un
/// reintento posterior no llegue a publicarse: el backend pudo recibirlo.
void test_sello_ya_publicado_no_se_anula(void) {
    const core::RegistroLectura r = registroSinHora();
    core::BaseTiempo sinHora;
    core::BaseTiempo conHora;
    conHora.fijar(42, EPOCH_EJEMPLO, 400);
    SelloMemoria p;
    std::string primero;
    {
        core::SelloEnvio sello(p);
        primero = publicar(sello, r, sinHora);  // salió (p. ej. sin PUBACK)
        TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(sello, r, conHora).c_str());
        sello.anularSiNoSalio(r);  // este reintento no salió
        TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(sello, r, conHora).c_str());
    }
    core::SelloEnvio trasReinicio(p);
    trasReinicio.anularSiNoSalio(r);  // sin obtener en este arranque: nada que anular
    TEST_ASSERT_EQUAL_STRING(primero.c_str(), publicar(trasReinicio, r, conHora).c_str());
}

/// Serializar con el sello equivale a serializar con la base que lo produjo.
void test_serializar_con_sello_equivale_a_con_base(void) {
    core::RegistroLectura r = registroSinHora();
    core::BaseTiempo base;
    TEST_ASSERT_EQUAL_STRING(core::serializarTelemetria(r, DEVICE, base).c_str(),
                             core::serializarTelemetria(r, DEVICE, core::sellarTiempo(r, base)).c_str());
    base.fijar(42, EPOCH_EJEMPLO, 400);
    TEST_ASSERT_EQUAL_STRING(core::serializarTelemetria(r, DEVICE, base).c_str(),
                             core::serializarTelemetria(r, DEVICE, core::sellarTiempo(r, base)).c_str());
    r.capturadoEpoch = EPOCH_EJEMPLO;
    r.poner(core::BANDERA_TIEMPO_SNTP, true);
    TEST_ASSERT_EQUAL_STRING(core::serializarTelemetria(r, DEVICE, base).c_str(),
                             core::serializarTelemetria(r, DEVICE, core::sellarTiempo(r, base)).c_str());
}

void run_tests_sello_envio(void) {
    RUN_TEST(test_reintento_tras_sincronizar_publica_los_mismos_bytes);
    RUN_TEST(test_reintento_tras_reiniciar_conserva_el_retrofechado);
    RUN_TEST(test_resincronizacion_no_mueve_el_captured_at_publicado);
    RUN_TEST(test_lectura_con_hora_sntp_no_escribe_sello);
    RUN_TEST(test_sello_ajeno_o_danado_no_se_reutiliza);
    RUN_TEST(test_fallo_al_guardar_el_sello_se_cuenta);
    RUN_TEST(test_serializar_con_sello_equivale_a_con_base);
    RUN_TEST(test_sello_se_anula_si_no_se_llego_a_publicar);
    RUN_TEST(test_sello_ya_publicado_no_se_anula);
}
