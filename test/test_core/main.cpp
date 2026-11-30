/**
 * Pruebas unitarias del host (`pio test -e native`).
 *
 * Todo `src/core/` es C++ portable sin Arduino y se verifica aquí sin
 * hardware y en cada push del CI.
 */
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

void run_tests_sensores(void);
void run_tests_tiempo(void);
void run_tests_contrato(void);
void run_tests_ack(void);
void run_tests_cola(void);
void run_tests_antirrebote(void);
void run_tests_backoff(void);
void run_tests_credenciales(void);
void run_tests_identidad(void);
void run_tests_consola(void);
void run_tests_ota(void);
void run_tests_pem(void);
void run_tests_posesion(void);
void run_tests_llenado_banco(void);
void run_tests_tiempo_guardado(void);
void run_tests_plazos_conexion(void);
void run_tests_reconexion(void);
void run_tests_bitacora_puerta(void);
void run_tests_bus_i2c(void);
void run_tests_estado_nodo(void);
void run_tests_certificado(void);
void run_tests_sello_envio(void);
void run_tests_montaje(void);
void run_tests_perdidas_nvs(void);
void run_tests_transmisor(void);

int main(int, char**) {
    UNITY_BEGIN();
    run_tests_sensores();
    run_tests_tiempo();
    run_tests_contrato();
    run_tests_ack();
    run_tests_cola();
    run_tests_antirrebote();
    run_tests_backoff();
    run_tests_credenciales();
    run_tests_identidad();
    run_tests_consola();
    run_tests_ota();
    run_tests_pem();
    run_tests_posesion();
    run_tests_llenado_banco();
    run_tests_tiempo_guardado();
    run_tests_plazos_conexion();
    run_tests_reconexion();
    run_tests_bitacora_puerta();
    run_tests_bus_i2c();
    run_tests_estado_nodo();
    run_tests_certificado();
    run_tests_sello_envio();
    run_tests_montaje();
    run_tests_perdidas_nvs();
    run_tests_transmisor();
    return UNITY_END();
}
