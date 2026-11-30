/**
 * HU-09 esc. 2: vigencia del certificado del broker (mbedTLS del core no
 * comprueba las fechas; ver core/Certificado.h).
 */
#include <unity.h>

#include "core/Certificado.h"
#include "core/Tiempo.h"

using core::FechaX509;
using core::VigenciaCertificado;

static FechaX509 fecha(int anio, int mes, int dia, int hora = 0, int minuto = 0, int segundo = 0) {
    FechaX509 f;
    f.anio = anio;
    f.mes = mes;
    f.dia = dia;
    f.hora = hora;
    f.minuto = minuto;
    f.segundo = segundo;
    return f;
}

// Certificado de ejemplo: válido del 2026-01-15 al 2027-01-15 (UTC).
static const FechaX509 DESDE = fecha(2026, 1, 15);
static const FechaX509 HASTA = fecha(2027, 1, 15, 23, 59, 59);
static const uint32_t EPOCH_28_11_2026 = 1795824000u;  // 2026-11-28T00:00:00Z

void test_epoch_de_fechas_conocidas(void) {
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(1970, 1, 1)) == 0);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(2024, 1, 1)) == (int64_t)core::EPOCH_MINIMA_VALIDA);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(2024, 2, 29, 12)) == 1709208000LL);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(2026, 11, 28)) == (int64_t)EPOCH_28_11_2026);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(2049, 12, 31, 23, 59, 59)) == 2524607999LL);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(1950, 1, 1)) == -631152000LL);
    TEST_ASSERT_TRUE(core::epochDesdeFechaX509(fecha(9999, 12, 31, 23, 59, 59)) == 253402300799LL);
}

void test_fechas_fuera_de_rango_son_invalidas(void) {
    TEST_ASSERT_TRUE(core::fechaX509Valida(fecha(2024, 2, 29)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 2, 29)));  // 2026 no es bisiesto
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2100, 2, 29)));  // múltiplo de 100
    TEST_ASSERT_TRUE(core::fechaX509Valida(fecha(2000, 2, 29)));   // múltiplo de 400
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 0, 10)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 13, 10)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 4, 31)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 4, 30, 24)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 4, 30, 23, 60)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(2026, 4, 30, 23, 59, 60)));
    TEST_ASSERT_FALSE(core::fechaX509Valida(fecha(1949, 12, 31)));
}

void test_certificado_vigente(void) {
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, EPOCH_28_11_2026) == VigenciaCertificado::Vigente);
}

void test_certificado_vencido_se_rechaza(void) {
    const FechaX509 vencioAyer = fecha(2026, 11, 27, 23, 59, 59);
    const VigenciaCertificado v = core::evaluarVigencia(DESDE, vencioAyer, EPOCH_28_11_2026);
    TEST_ASSERT_TRUE(v == VigenciaCertificado::Vencido);
    TEST_ASSERT_TRUE(core::vigenciaRechaza(v));
    TEST_ASSERT_EQUAL_STRING("vencido", core::nombreVigencia(v));
}

void test_certificado_aun_no_valido_se_rechaza(void) {
    const VigenciaCertificado v = core::evaluarVigencia(fecha(2026, 12, 1), HASTA, EPOCH_28_11_2026);
    TEST_ASSERT_TRUE(v == VigenciaCertificado::AunNoValido);
    TEST_ASSERT_TRUE(core::vigenciaRechaza(v));
}

void test_los_extremos_del_periodo_son_inclusivos(void) {
    const uint32_t inicio = (uint32_t)core::epochDesdeFechaX509(DESDE);
    const uint32_t fin = (uint32_t)core::epochDesdeFechaX509(HASTA);
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, inicio) == VigenciaCertificado::Vigente);
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, fin) == VigenciaCertificado::Vigente);
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, inicio - 1) == VigenciaCertificado::AunNoValido);
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, fin + 1) == VigenciaCertificado::Vencido);
}

void test_sin_hora_sntp_no_decide(void) {
    // Antes de SNTP el ESP32 cuenta desde 1970: no se puede afirmar que venció
    // (este certificado venció el 2025-01-01).
    const VigenciaCertificado v = core::evaluarVigencia(fecha(2024, 1, 1), fecha(2025, 1, 1), 0);
    TEST_ASSERT_TRUE(v == VigenciaCertificado::SinHora);
    TEST_ASSERT_FALSE(core::vigenciaRechaza(v));
    TEST_ASSERT_TRUE(core::evaluarVigencia(DESDE, HASTA, core::EPOCH_MINIMA_VALIDA - 1) == VigenciaCertificado::SinHora);
}

void test_fecha_corrupta_se_rechaza_aun_sin_hora(void) {
    TEST_ASSERT_TRUE(core::evaluarVigencia(fecha(2026, 2, 30), HASTA, 0) == VigenciaCertificado::FechaInvalida);
    // notBefore posterior a notAfter.
    const VigenciaCertificado v = core::evaluarVigencia(HASTA, DESDE, EPOCH_28_11_2026);
    TEST_ASSERT_TRUE(v == VigenciaCertificado::FechaInvalida);
    TEST_ASSERT_TRUE(core::vigenciaRechaza(v));
}

void test_la_cadena_toma_la_peor_vigencia(void) {
    using V = VigenciaCertificado;
    TEST_ASSERT_TRUE(core::peorVigencia(V::Vigente, V::Vigente) == V::Vigente);
    TEST_ASSERT_TRUE(core::peorVigencia(V::Vigente, V::SinHora) == V::SinHora);
    TEST_ASSERT_TRUE(core::peorVigencia(V::Vencido, V::Vigente) == V::Vencido);  // intermedia vencida
    TEST_ASSERT_TRUE(core::peorVigencia(V::AunNoValido, V::Vencido) == V::Vencido);
    TEST_ASSERT_TRUE(core::peorVigencia(V::Vencido, V::FechaInvalida) == V::FechaInvalida);
}

// HU-09 esc. 2 (brecha del 29/11/2026): sin hora SNTP la vigencia es SinHora y
// el CONNECT, que lleva el token, salía igual. Con un certificado vencido y sin
// SNTP se transmitían credenciales hasta que llegaba la hora.
void test_hu09_esc2_sin_hora_el_connect_con_token_no_sale(void) {
    using core::EnvioCredenciales;
    // Certificado vencido el 2025-01-01 y nodo sin SNTP (cuenta desde 1970).
    const VigenciaCertificado v = core::evaluarVigencia(fecha(2024, 1, 1), fecha(2025, 1, 1), 0);
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(v) == EnvioCredenciales::EsperarHora);
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(VigenciaCertificado::Vigente) == EnvioCredenciales::Enviar);
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(VigenciaCertificado::Vencido) == EnvioCredenciales::Rechazar);
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(VigenciaCertificado::AunNoValido) == EnvioCredenciales::Rechazar);
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(VigenciaCertificado::FechaInvalida) ==
                     EnvioCredenciales::Rechazar);
}

void test_hu09_esc2_sin_hora_ni_siquiera_se_abre_tls(void) {
    // Antes del handshake: sin época válida no hay con qué evaluar la vigencia.
    TEST_ASSERT_FALSE(core::horaPermiteEvaluarVigencia(0));
    TEST_ASSERT_FALSE(core::horaPermiteEvaluarVigencia(core::EPOCH_MINIMA_VALIDA - 1));
    TEST_ASSERT_TRUE(core::horaPermiteEvaluarVigencia(core::EPOCH_MINIMA_VALIDA));
    TEST_ASSERT_TRUE(core::horaPermiteEvaluarVigencia(EPOCH_28_11_2026));
}

void test_hu09_esc2_espera_de_hora_avisa_al_cruzar_el_tope(void) {
    core::EsperaHoraCertificado espera(300000);  // tope de 5 min
    TEST_ASSERT_FALSE(espera.esperando());
    TEST_ASSERT_FALSE(espera.registrarSinHora(1000));  // empieza la espera
    TEST_ASSERT_TRUE(espera.esperando());
    TEST_ASSERT_FALSE(espera.topeSuperado());
    TEST_ASSERT_FALSE(espera.registrarSinHora(1000 + 299999));
    TEST_ASSERT_EQUAL_UINT32(299999, espera.esperaMs(1000 + 299999));
    // Cruzar el tope avisa UNA vez; el CONNECT sigue sin salir (no hay excepción).
    TEST_ASSERT_TRUE(espera.registrarSinHora(1000 + 300000));
    TEST_ASSERT_TRUE(espera.topeSuperado());
    TEST_ASSERT_FALSE(espera.registrarSinHora(1000 + 300500));
    TEST_ASSERT_EQUAL_UINT32(1, espera.avisos());
    // Sigue sin hora: se repite el aviso (y el reintento de SNTP) cada tope.
    TEST_ASSERT_FALSE(espera.registrarSinHora(1000 + 599999));
    TEST_ASSERT_TRUE(espera.registrarSinHora(1000 + 600000));
    TEST_ASSERT_EQUAL_UINT32(2, espera.avisos());
}

void test_hu09_esc2_espera_de_hora_termina_con_sntp(void) {
    core::EsperaHoraCertificado espera(60000);
    espera.registrarSinHora(0);
    TEST_ASSERT_TRUE(espera.registrarSinHora(60000));
    espera.registrarHora();
    TEST_ASSERT_FALSE(espera.esperando());
    TEST_ASSERT_FALSE(espera.topeSuperado());
    TEST_ASSERT_EQUAL_UINT32(0, espera.esperaMs(70000));
    // Una espera nueva cuenta desde cero (el total de avisos se conserva).
    TEST_ASSERT_FALSE(espera.registrarSinHora(70000));
    TEST_ASSERT_FALSE(espera.registrarSinHora(129999));
    TEST_ASSERT_TRUE(espera.registrarSinHora(130000));
    TEST_ASSERT_EQUAL_UINT32(2, espera.avisos());
}

void test_hu09_esc2_espera_de_hora_sobrevive_al_desbordamiento_de_millis(void) {
    core::EsperaHoraCertificado espera(10000);
    const uint32_t inicio = 0xFFFFF000u;  // ~4 s antes del desbordamiento
    TEST_ASSERT_FALSE(espera.registrarSinHora(inicio));
    TEST_ASSERT_FALSE(espera.registrarSinHora(inicio + 9999u));  // ya desbordó
    TEST_ASSERT_TRUE(espera.registrarSinHora(inicio + 10000u));
    TEST_ASSERT_EQUAL_UINT32(10000, espera.esperaMs(inicio + 10000u));
}

void test_hu09_esc2_tope_de_espera_nulo_no_desactiva_la_espera(void) {
    // Un tope 0 (mal configurado) no abre una excepción: solo avisa en cada intento.
    core::EsperaHoraCertificado espera(0);
    TEST_ASSERT_TRUE(espera.registrarSinHora(5));
    TEST_ASSERT_TRUE(espera.esperando());
    TEST_ASSERT_TRUE(core::decidirEnvioCredenciales(VigenciaCertificado::SinHora) ==
                     core::EnvioCredenciales::EsperarHora);
}

void run_tests_certificado(void) {
    RUN_TEST(test_epoch_de_fechas_conocidas);
    RUN_TEST(test_fechas_fuera_de_rango_son_invalidas);
    RUN_TEST(test_certificado_vigente);
    RUN_TEST(test_certificado_vencido_se_rechaza);
    RUN_TEST(test_certificado_aun_no_valido_se_rechaza);
    RUN_TEST(test_los_extremos_del_periodo_son_inclusivos);
    RUN_TEST(test_sin_hora_sntp_no_decide);
    RUN_TEST(test_fecha_corrupta_se_rechaza_aun_sin_hora);
    RUN_TEST(test_la_cadena_toma_la_peor_vigencia);
    RUN_TEST(test_hu09_esc2_sin_hora_el_connect_con_token_no_sale);
    RUN_TEST(test_hu09_esc2_sin_hora_ni_siquiera_se_abre_tls);
    RUN_TEST(test_hu09_esc2_espera_de_hora_avisa_al_cruzar_el_tope);
    RUN_TEST(test_hu09_esc2_espera_de_hora_termina_con_sntp);
    RUN_TEST(test_hu09_esc2_espera_de_hora_sobrevive_al_desbordamiento_de_millis);
    RUN_TEST(test_hu09_esc2_tope_de_espera_nulo_no_desactiva_la_espera);
}
