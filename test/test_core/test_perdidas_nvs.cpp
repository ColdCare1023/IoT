/**
 * HU-06 esc. 3 / HU-07 esc. 1: el contador persistente de pérdidas y los
 * descartes de cuarentena en NVS, compatibles con un rollback OTA.
 *
 * El firmware previo lee la clave `perdidas` con un búfer de 44 B (PER1).
 * Preferences::getBytes devuelve 0 si el blob guardado es mayor que el búfer:
 * si la clave pasara a otro tamaño, tras volver a la imagen anterior (OTA con
 * rollback) se perdería `perdidas_total`, el episodio abierto y los descartes.
 */
#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/PerdidasPersistentes.h"

/// NVS en memoria con la semántica de Preferences::getBytes.
class ClavesMemoria : public core::AlmacenClaves {
public:
    std::map<std::string, std::vector<uint8_t>> blobs;
    int escrituras = 0;
    size_t leer(const char* clave, uint8_t* datos, size_t maximo) override {
        auto it = blobs.find(clave);
        if (it == blobs.end() || it->second.size() > maximo) return 0;  // como getBytes
        std::memcpy(datos, it->second.data(), it->second.size());
        return it->second.size();
    }
    bool escribir(const char* clave, const uint8_t* datos, size_t longitud) override {
        escrituras++;
        blobs[clave] = std::vector<uint8_t>(datos, datos + longitud);
        return true;
    }
};

static uint32_t u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/// Réplica exacta de `PerdidasNVS::cargar` del firmware previo (origin/main).
static bool cargarComoFirmwarePrevio(ClavesMemoria& nvs, core::EstadoPerdidas& e) {
    uint8_t b[44];
    const size_t n = nvs.leer("perdidas", b, sizeof(b));
    if (n != sizeof(b) || b[0] != 'P' || b[1] != 'E' || b[2] != 'R' || b[3] != '1') return false;
    if (core::crc32(b, 40) != u32(&b[40])) return false;
    e.total = u32(&b[4]);
    e.episodio = u32(&b[8]);
    e.episodioAbierto = u32(&b[12]) != 0;
    e.desdeSeq = u32(&b[20]);
    e.hastaSeq = u32(&b[32]);
    return true;
}

static core::EstadoPerdidas estadoConDescartes() {
    core::EstadoPerdidas e;
    e.total = 17;
    e.episodio = 5;
    e.episodioAbierto = true;
    e.desdeBoot = 3;
    e.desdeSeq = 100;
    e.desdeEpoch = 1790350200u;
    e.hastaBoot = 3;
    e.hastaSeq = 104;
    e.hastaEpoch = 1790350320u;
    e.cuarentenaDescartados = 9;
    e.descarteBoot = 4;
    e.descarteSeq = 812;
    e.descarteMotivo = 3;
    e.descarteDesdeBoot = 4;
    e.descarteDesdeSeq = 790;
    e.descarteLote = 23;
    return e;
}

/// La brecha: con descartes de cuarentena, `perdidas` debe seguir siendo PER1
/// de 44 B que el firmware previo lee entero (no se reinicia el contador).
void test_rollback_ota_sigue_leyendo_perdidas_per1(void) {
    ClavesMemoria nvs;
    core::PerdidasEnClaves persistencia(nvs);
    TEST_ASSERT_TRUE(persistencia.guardar(estadoConDescartes()));
    TEST_ASSERT_EQUAL_UINT32(44u, (uint32_t)nvs.blobs["perdidas"].size());

    core::EstadoPerdidas previo;
    TEST_ASSERT_TRUE(cargarComoFirmwarePrevio(nvs, previo));
    TEST_ASSERT_EQUAL_UINT32(17, previo.total);
    TEST_ASSERT_EQUAL_UINT32(5, previo.episodio);
    TEST_ASSERT_TRUE(previo.episodioAbierto);
    TEST_ASSERT_EQUAL_UINT32(100, previo.desdeSeq);
    TEST_ASSERT_EQUAL_UINT32(104, previo.hastaSeq);
}

/// Los descartes de cuarentena van en su propia clave con CRC y vuelven
/// completos al cargar; la PER1 que escribe un firmware previo se sigue leyendo.
void test_descartes_de_cuarentena_en_clave_propia(void) {
    ClavesMemoria nvs;
    {
        core::PerdidasEnClaves persistencia(nvs);
        persistencia.guardar(estadoConDescartes());
    }
    TEST_ASSERT_EQUAL_UINT32((uint32_t)core::TAM_NVS_DESCARTES_CUARENTENA,
                             (uint32_t)nvs.blobs[core::CLAVE_NVS_DESCARTES_CUARENTENA].size());
    core::PerdidasEnClaves persistencia(nvs);
    core::EstadoPerdidas e;
    TEST_ASSERT_TRUE(persistencia.cargar(e));
    TEST_ASSERT_EQUAL_UINT32(17, e.total);
    TEST_ASSERT_EQUAL_UINT32(1790350320u, e.hastaEpoch);
    TEST_ASSERT_EQUAL_UINT32(9, e.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(4, e.descarteBoot);
    TEST_ASSERT_EQUAL_UINT32(812, e.descarteSeq);
    TEST_ASSERT_EQUAL_UINT8(3, e.descarteMotivo);

    // Descartes dañados: se ignoran sin perder el contador de pérdidas.
    nvs.blobs[core::CLAVE_NVS_DESCARTES_CUARENTENA][6] ^= 0xFF;
    core::PerdidasEnClaves otra(nvs);
    TEST_ASSERT_TRUE(otra.cargar(e));
    TEST_ASSERT_EQUAL_UINT32(17, e.total);
    TEST_ASSERT_EQUAL_UINT32(0, e.cuarentenaDescartados);

    // Solo PER1 (firmware previo, sin la clave nueva).
    nvs.blobs.erase(core::CLAVE_NVS_DESCARTES_CUARENTENA);
    core::PerdidasEnClaves soloPer1(nvs);
    TEST_ASSERT_TRUE(soloPer1.cargar(e));
    TEST_ASSERT_EQUAL_UINT32(17, e.total);
    TEST_ASSERT_EQUAL_UINT32(0, e.cuarentenaDescartados);
}

/// HU-06 esc. 3: el rango del último lote descartado va en una clave aparte
/// ("cuar_rango"): "cuar_desc" conserva sus 24 B y una imagen previa (rollback
/// OTA) la sigue leyendo entera.
void test_rango_de_descartes_en_clave_propia(void) {
    ClavesMemoria nvs;
    {
        core::PerdidasEnClaves persistencia(nvs);
        TEST_ASSERT_TRUE(persistencia.guardar(estadoConDescartes()));
    }
    TEST_ASSERT_EQUAL_UINT32(24u, (uint32_t)nvs.blobs[core::CLAVE_NVS_DESCARTES_CUARENTENA].size());
    TEST_ASSERT_EQUAL_UINT32((uint32_t)core::TAM_NVS_RANGO_DESCARTES,
                             (uint32_t)nvs.blobs[core::CLAVE_NVS_RANGO_DESCARTES].size());
    core::PerdidasEnClaves persistencia(nvs);
    core::EstadoPerdidas e;
    TEST_ASSERT_TRUE(persistencia.cargar(e));
    TEST_ASSERT_EQUAL_UINT32(4, e.descarteDesdeBoot);
    TEST_ASSERT_EQUAL_UINT32(790, e.descarteDesdeSeq);
    TEST_ASSERT_EQUAL_UINT32(23, e.descarteLote);
    TEST_ASSERT_EQUAL_UINT32(812, e.descarteSeq);

    // Dañada: se ignora sin perder el resto.
    nvs.blobs[core::CLAVE_NVS_RANGO_DESCARTES][5] ^= 0xFF;
    core::PerdidasEnClaves otra(nvs);
    core::EstadoPerdidas f;
    TEST_ASSERT_TRUE(otra.cargar(f));
    TEST_ASSERT_EQUAL_UINT32(9, f.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(0, f.descarteLote);
}

/// NVS se desgasta: guardar solo reescribe la clave cuyo contenido cambió.
void test_guardar_solo_reescribe_la_clave_que_cambio(void) {
    ClavesMemoria nvs;
    core::PerdidasEnClaves persistencia(nvs);
    core::EstadoPerdidas e = estadoConDescartes();
    persistencia.guardar(e);
    TEST_ASSERT_EQUAL_INT(3, nvs.escrituras);  // PER1, descartes y rango
    e.cuarentenaDescartados++;
    persistencia.guardar(e);
    TEST_ASSERT_EQUAL_INT(4, nvs.escrituras);  // solo la de descartes
    e.total++;
    persistencia.guardar(e);
    TEST_ASSERT_EQUAL_INT(5, nvs.escrituras);  // solo PER1
}

void test_sin_nada_guardado_no_carga(void) {
    ClavesMemoria nvs;
    core::PerdidasEnClaves persistencia(nvs);
    core::EstadoPerdidas e;
    TEST_ASSERT_FALSE(persistencia.cargar(e));
}

void run_tests_perdidas_nvs(void) {
    RUN_TEST(test_rollback_ota_sigue_leyendo_perdidas_per1);
    RUN_TEST(test_descartes_de_cuarentena_en_clave_propia);
    RUN_TEST(test_rango_de_descartes_en_clave_propia);
    RUN_TEST(test_guardar_solo_reescribe_la_clave_que_cambio);
    RUN_TEST(test_sin_nada_guardado_no_carga);
}
