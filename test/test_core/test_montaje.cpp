/**
 * HU-06 esc. 2: al montar LittleFS tras un corte se recuperan los registros
 * válidos y solo se descarta lo comprobadamente corrupto, dejando evidencia.
 *
 * Antes, al primer fallo de `LittleFS.begin(false)` se formateaba toda la
 * partición (BufferLittleFS.cpp). Ahora se reintenta el montaje y, si de
 * verdad no monta, la evidencia se guarda en NVS ANTES de formatear. Formatear
 * o no sigue siendo una decisión del equipo (`formatearSiNoMonta`).
 */
#include <unity.h>

#include <vector>

#include "core/MontajeBuffer.h"

using core::ResultadoMontaje;

/// Doble del sistema de archivos: falla los primeros `fallosAntesDeMontar`
/// montajes y registra el orden de las operaciones.
class FsGuion : public core::SistemaArchivos {
public:
    bool particion = true;
    int fallosAntesDeMontar = 0;
    bool formateoMonta = true;
    int montajes = 0;
    int formateos = 0;
    std::vector<uint32_t> esperas;
    int escriturasAlFormatear = -1;  ///< escrituras de evidencia vistas al formatear
    const int* escrituras = nullptr;

    bool hayParticion() override { return particion; }
    bool montar() override { return ++montajes > fallosAntesDeMontar; }
    bool formatearYMontar() override {
        formateos++;
        if (escrituras != nullptr) escriturasAlFormatear = *escrituras;
        return formateoMonta;
    }
    void esperar(uint32_t ms) override { esperas.push_back(ms); }
};

class EvidenciaMemoria : public core::PersistenciaMontaje {
public:
    core::EvidenciaMontaje guardada;
    bool hay = false;
    bool fallar = false;
    int escrituras = 0;
    bool cargar(core::EvidenciaMontaje& e) override {
        if (!hay) return false;
        e = guardada;
        return true;
    }
    bool guardar(const core::EvidenciaMontaje& e) override {
        escrituras++;
        if (fallar) return false;
        guardada = e;
        hay = true;
        return true;
    }
};

/// Un fallo transitorio del montaje ya no borra el buffer: se reintenta y,
/// si monta, no se formatea; el reintento queda contado.
void test_montaje_que_falla_una_vez_no_formatea(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1;
    EvidenciaMemoria p;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 7, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Montado);
    TEST_ASSERT_EQUAL_INT(0, fs.formateos);
    TEST_ASSERT_EQUAL_UINT32(1, inf.intentosFallidos);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)fs.esperas.size());
    TEST_ASSERT_EQUAL_UINT32(1, p.guardada.montajesConReintento);
    TEST_ASSERT_EQUAL_UINT32(0, p.guardada.formateos);
}

/// Montaje normal: ni esperas ni escrituras en NVS.
void test_montaje_normal_no_escribe_evidencia(void) {
    FsGuion fs;
    EvidenciaMemoria p;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 7, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Montado);
    TEST_ASSERT_EQUAL_UINT32(0, inf.intentosFallidos);
    TEST_ASSERT_EQUAL_INT(0, p.escrituras);
    TEST_ASSERT_TRUE(fs.esperas.empty());
}

/// Si no monta en ningún intento, la evidencia persistente (conteo, boot_id e
/// intentos) se escribe ANTES de formatear: un corte durante el formateo no
/// la pierde.
void test_sin_montaje_deja_evidencia_antes_de_formatear(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    EvidenciaMemoria p;
    fs.escrituras = &p.escrituras;
    core::PoliticaMontaje politica;
    politica.intentos = 3;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
    TEST_ASSERT_EQUAL_INT(3, fs.montajes);
    TEST_ASSERT_EQUAL_INT(1, fs.formateos);
    TEST_ASSERT_EQUAL_INT(1, fs.escriturasAlFormatear);  // ya estaba escrita
    TEST_ASSERT_TRUE(inf.evidenciaPersistida);
    TEST_ASSERT_EQUAL_UINT32(3, inf.intentosFallidos);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardada.formateos);
    TEST_ASSERT_EQUAL_UINT32(9, p.guardada.ultimoFormateoBoot);
    TEST_ASSERT_EQUAL_UINT32(3, p.guardada.fallosUltimoEpisodio);
}

/// Sin la partición etiquetada no hay nada que formatear.
void test_sin_particion_no_se_formatea(void) {
    FsGuion fs;
    fs.particion = false;
    EvidenciaMemoria p;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::SinParticion);
    TEST_ASSERT_EQUAL_INT(0, fs.montajes);
    TEST_ASSERT_EQUAL_INT(0, fs.formateos);
}

/// Con la política de no formatear el nodo sigue sin buffer (cada lectura se
/// cuenta como perdida) y la partición queda intacta para recuperarla.
void test_politica_sin_formateo_conserva_la_particion(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    EvidenciaMemoria p;
    core::PoliticaMontaje politica;
    politica.formatearSiNoMonta = false;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Fallido);
    TEST_ASSERT_EQUAL_INT(0, fs.formateos);
    TEST_ASSERT_EQUAL_UINT32(0, p.guardada.formateos);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardada.montajesFallidos);
    TEST_ASSERT_EQUAL_UINT32(politica.intentos, p.guardada.fallosUltimoEpisodio);
}

/// La evidencia se acumula entre arranques; un NVS que no escribe se informa
/// (el evento `arranque` lo lleva) y no impide formatear.
void test_evidencia_acumula_entre_arranques(void) {
    EvidenciaMemoria p;
    {
        FsGuion fs;
        fs.fallosAntesDeMontar = 1000;
        core::montarSistemaArchivos(fs, p, 3, core::PoliticaMontaje());
    }
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 4, core::PoliticaMontaje());
    TEST_ASSERT_EQUAL_UINT32(2, inf.evidencia.formateos);
    TEST_ASSERT_EQUAL_UINT32(4, inf.evidencia.ultimoFormateoBoot);

    p.fallar = true;
    FsGuion otro;
    otro.fallosAntesDeMontar = 1000;
    inf = core::montarSistemaArchivos(otro, p, 5, core::PoliticaMontaje());
    TEST_ASSERT_FALSE(inf.evidenciaPersistida);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
}

void run_tests_montaje(void) {
    RUN_TEST(test_montaje_que_falla_una_vez_no_formatea);
    RUN_TEST(test_montaje_normal_no_escribe_evidencia);
    RUN_TEST(test_sin_montaje_deja_evidencia_antes_de_formatear);
    RUN_TEST(test_sin_particion_no_se_formatea);
    RUN_TEST(test_politica_sin_formateo_conserva_la_particion);
    RUN_TEST(test_evidencia_acumula_entre_arranques);
}
