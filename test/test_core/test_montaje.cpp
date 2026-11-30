/**
 * HU-06 esc. 2: al montar LittleFS tras un corte se recuperan los registros
 * válidos y solo se descarta lo comprobadamente corrupto, dejando evidencia.
 *
 * Antes, al primer fallo de `LittleFS.begin(false)` se formateaba toda la
 * partición (BufferLittleFS.cpp). Ahora se reintenta el montaje y, si de
 * verdad no monta, la evidencia y un volcado acotado del superbloque se
 * guardan en NVS ANTES de formatear. Formatear o no es una decisión provisional
 * (`formatearSiNoMonta`).
 */
#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "core/ColaLecturas.h"
#include "core/Consola.h"
#include "core/MontajeBuffer.h"
#include "core/Registro.h"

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
    /// HU-06 esc. 2: contenido crudo de la partición (8 KB: bloques 0 y 1).
    std::vector<uint8_t> crudo = std::vector<uint8_t>(8192, 0xFF);
    bool lecturaFalla = false;
    int lecturasCrudas = 0;
    size_t volcadoAlFormatear = 0;  ///< bytes de volcado ya guardados al formatear
    const std::vector<uint8_t>* volcado = nullptr;

    bool borrarAlFormatear = false;  ///< simula que el formateo pisa los datos
    bool hayParticion() override { return particion; }
    size_t bytesParticion() override { return crudo.size(); }
    bool leerCrudo(size_t desplazamiento, uint8_t* datos, size_t longitud) override {
        lecturasCrudas++;
        if (lecturaFalla || desplazamiento + longitud > crudo.size()) return false;
        std::memcpy(datos, &crudo[desplazamiento], longitud);
        return true;
    }
    bool montar() override { return ++montajes > fallosAntesDeMontar; }
    bool formatearYMontar() override {
        formateos++;
        if (escrituras != nullptr) escriturasAlFormatear = *escrituras;
        if (volcado != nullptr) volcadoAlFormatear = volcado->size();
        if (borrarAlFormatear) std::fill(crudo.begin(), crudo.end(), (uint8_t)0xFF);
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
    std::vector<uint8_t> volcado;
    bool fallarVolcado = false;
    bool guardarVolcado(const uint8_t datos[core::TAM_VOLCADO_MONTAJE]) override {
        if (fallarVolcado) return false;
        volcado.assign(datos, datos + core::TAM_VOLCADO_MONTAJE);
        return true;
    }
};

/// Partición con un superbloque de LittleFS reconocible en los bloques 0 y 1.
static void ponerSuperbloque(FsGuion& fs) {
    for (size_t b = 0; b < 2; ++b) {
        uint8_t* p = &fs.crudo[b * core::VOLCADO_TAM_BLOQUE_FS];
        for (size_t i = 0; i < core::VOLCADO_BYTES_POR_BLOQUE; ++i) p[i] = (uint8_t)(i + b);
        std::memcpy(p + 8, "littlefs", 8);
    }
}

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

// ── HU-06 esc. 2: volcado acotado ANTES de formatear ─────────────────────

/// Si no monta, antes de formatear se copia a NVS el comienzo de los bloques 0
/// y 1 (el par de metadatos con el superbloque de LittleFS): el formateo ya no
/// borra la única evidencia del fallo.
void test_sin_montaje_vuelca_el_superbloque_antes_de_formatear(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    ponerSuperbloque(fs);
    EvidenciaMemoria p;
    fs.volcado = &p.volcado;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
    TEST_ASSERT_EQUAL_UINT32(core::TAM_VOLCADO_MONTAJE, (uint32_t)fs.volcadoAlFormatear);  // antes
    TEST_ASSERT_TRUE(inf.volcadoGuardado);
    TEST_ASSERT_EQUAL_UINT32(2 * core::VOLCADO_BYTES_POR_BLOQUE, inf.volcadoBytes);

    core::VolcadoMontaje v;
    TEST_ASSERT_TRUE(core::decodificarVolcadoMontaje(p.volcado.data(), p.volcado.size(), v));
    TEST_ASSERT_EQUAL_UINT32(9, v.bootId);
    TEST_ASSERT_EQUAL_UINT32(3, v.intentosFallidos);
    TEST_ASSERT_EQUAL_UINT32(2 * core::VOLCADO_BYTES_POR_BLOQUE, v.bytesLeidos);
    TEST_ASSERT_EQUAL_MEMORY(&fs.crudo[0], v.datos, core::VOLCADO_BYTES_POR_BLOQUE);
    TEST_ASSERT_EQUAL_MEMORY(&fs.crudo[core::VOLCADO_TAM_BLOQUE_FS], v.datos + core::VOLCADO_BYTES_POR_BLOQUE,
                             core::VOLCADO_BYTES_POR_BLOQUE);

    const std::string j = core::exportarVolcadoMontaje(p.volcado.data(), p.volcado.size());
    TEST_ASSERT_TRUE(j.find("\"integro\":true") != std::string::npos);
    TEST_ASSERT_TRUE(j.find("\"superbloque_littlefs\":true") != std::string::npos);
    TEST_ASSERT_TRUE(j.find("\"boot_id\":9") != std::string::npos);
    TEST_ASSERT_TRUE(j.find("6c6974746c656673") != std::string::npos);  // "littlefs" en hex
}

/// Con la política de no formatear el volcado también queda (es evidencia del
/// fallo, no solo un respaldo previo al formateo).
void test_sin_montaje_y_sin_formateo_tambien_vuelca(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    ponerSuperbloque(fs);
    EvidenciaMemoria p;
    core::PoliticaMontaje politica;
    politica.formatearSiNoMonta = false;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Fallido);
    TEST_ASSERT_TRUE(inf.volcadoGuardado);
    TEST_ASSERT_EQUAL_UINT32(core::TAM_VOLCADO_MONTAJE, (uint32_t)p.volcado.size());
}

/// Montaje normal o con reintento: ni se lee la partición en crudo ni se vuelca.
void test_montaje_correcto_no_vuelca(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1;
    EvidenciaMemoria p;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Montado);
    TEST_ASSERT_EQUAL_INT(0, fs.lecturasCrudas);
    TEST_ASSERT_TRUE(p.volcado.empty());
    TEST_ASSERT_FALSE(inf.volcadoGuardado);
}

/// Si la partición ni siquiera se puede leer en crudo, el volcado queda igual
/// (0 bytes leídos): también es evidencia. Y se formatea.
void test_volcado_con_lectura_fallida_queda_registrado(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    fs.lecturaFalla = true;
    EvidenciaMemoria p;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
    TEST_ASSERT_TRUE(inf.volcadoGuardado);
    TEST_ASSERT_EQUAL_UINT32(0, inf.volcadoBytes);
    const std::string j = core::exportarVolcadoMontaje(p.volcado.data(), p.volcado.size());
    TEST_ASSERT_TRUE(j.find("\"bytes_leidos\":0") != std::string::npos);
    TEST_ASSERT_TRUE(j.find("\"superbloque_littlefs\":false") != std::string::npos);
}

/// Un NVS que no acepta el volcado se informa (evento `arranque`); no impide
/// formatear. Y la política puede desactivar el volcado.
void test_volcado_que_no_se_guarda_se_informa_y_politica_sin_volcado(void) {
    FsGuion fs;
    fs.fallosAntesDeMontar = 1000;
    EvidenciaMemoria p;
    p.fallarVolcado = true;
    core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, core::PoliticaMontaje());
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
    TEST_ASSERT_FALSE(inf.volcadoGuardado);

    FsGuion otro;
    otro.fallosAntesDeMontar = 1000;
    EvidenciaMemoria q;
    core::PoliticaMontaje politica;
    politica.volcarAntesDeFormatear = false;
    inf = core::montarSistemaArchivos(otro, q, 9, politica);
    TEST_ASSERT_EQUAL_INT(0, otro.lecturasCrudas);
    TEST_ASSERT_TRUE(q.volcado.empty());
}

/// Un volcado dañado se exporta como no íntegro, no se oculta.
void test_volcado_danado_se_marca(void) {
    uint8_t b[core::TAM_VOLCADO_MONTAJE];
    core::VolcadoMontaje v;
    v.bootId = 4;
    v.bytesLeidos = 512;
    core::codificarVolcadoMontaje(v, b);
    b[40] ^= 0xFF;
    core::VolcadoMontaje leido;
    TEST_ASSERT_FALSE(core::decodificarVolcadoMontaje(b, sizeof(b), leido));
    const std::string j = core::exportarVolcadoMontaje(b, sizeof(b));
    TEST_ASSERT_TRUE(j.find("\"integro\":false") != std::string::npos);
}

/// El comando `volcado` exige la consola desbloqueada (IOT-002).
void test_comando_volcado_exige_desbloqueo(void) {
    TEST_ASSERT_TRUE(core::comandoRequiereDesbloqueo("volcado", ""));
}

// ── HU-06 esc. 2: rescate en crudo de los registros válidos antes de formatear ──

static core::RegistroLectura registroRescate(uint32_t boot, uint32_t seq) {
    core::RegistroLectura r;
    r.bootId = boot;
    r.seqNo = seq;
    r.uptimeS = seq * 10;
    r.capturadoEpoch = 1790350200u + seq * 10;
    r.poner(core::BANDERA_TIEMPO_SNTP, true);
    core::fijarDS18B20(r, core::LecturaSensor::ok(5.0f));
    return r;
}

static void ponerRegistro(FsGuion& fs, size_t desplazamiento, const core::RegistroLectura& r) {
    core::codificarRegistro(r, &fs.crudo[desplazamiento]);
}

/// Con el volumen sin montar no hay archivos, pero los registros siguen en
/// flash con su CRC: se buscan en crudo (alineados en un bloque de datos o
/// sueltos dentro de los metadatos) ANTES de formatear, se descartan solo los
/// que fallan el CRC y las copias repetidas, y se devuelven en orden FIFO.
void test_sin_montaje_rescata_los_registros_validos_antes_de_formatear(void) {
    FsGuion fs;
    fs.crudo.assign(16384, 0xFF);
    fs.fallosAntesDeMontar = 1000;
    fs.borrarAlFormatear = true;
    ponerSuperbloque(fs);
    ponerRegistro(fs, 2 * 4096 + 0, registroRescate(4, 11));
    ponerRegistro(fs, 2 * 4096 + 40, registroRescate(4, 12));
    ponerRegistro(fs, 2 * 4096 + 80, registroRescate(5, 1));
    ponerRegistro(fs, 3 * 4096 + 123, registroRescate(4, 10));  // suelto (archivo pequeño en metadatos)
    ponerRegistro(fs, 3 * 4096 + 500, registroRescate(4, 12));  // copia vieja (COW): se ignora
    ponerRegistro(fs, 3 * 4096 + 900, registroRescate(5, 2));
    fs.crudo[3 * 4096 + 900 + 20] ^= 0x55;                       // CRC inválido: no se rescata
    ponerRegistro(fs, 4096 - 20, registroRescate(3, 1));         // cruza el borde de lectura
    EvidenciaMemoria p;
    core::PoliticaMontaje politica;
    politica.maxRescate = 100;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Formateado);
    TEST_ASSERT_EQUAL_UINT32(5, (uint32_t)inf.rescatados.size());
    const uint32_t esperado[5][2] = {{3, 1}, {4, 10}, {4, 11}, {4, 12}, {5, 1}};
    for (size_t i = 0; i < 5; ++i) {
        TEST_ASSERT_EQUAL_UINT32(esperado[i][0], inf.rescatados[i].bootId);
        TEST_ASSERT_EQUAL_UINT32(esperado[i][1], inf.rescatados[i].seqNo);
    }
    TEST_ASSERT_EQUAL_UINT32(1, inf.rescateCorruptos);
    TEST_ASSERT_EQUAL_UINT32(0, inf.rescateFueraDeTope);
    TEST_ASSERT_TRUE(inf.rescateCompleto);
}

/// RAM acotada: si hay más registros válidos que `maxRescate`, se conservan
/// los más recientes (los que con más probabilidad seguían sin acuse) y lo
/// que no cupo queda contado.
void test_rescate_en_crudo_acotado_conserva_los_mas_recientes(void) {
    FsGuion fs;
    fs.crudo.assign(16384, 0xFF);
    fs.fallosAntesDeMontar = 1000;
    for (uint32_t k = 0; k < 6; ++k) ponerRegistro(fs, 2 * 4096 + k * 40, registroRescate(7, k + 1));
    EvidenciaMemoria p;
    core::PoliticaMontaje politica;
    politica.maxRescate = 2;
    const core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)inf.rescatados.size());
    TEST_ASSERT_EQUAL_UINT32(5, inf.rescatados[0].seqNo);
    TEST_ASSERT_EQUAL_UINT32(6, inf.rescatados[1].seqNo);
    TEST_ASSERT_EQUAL_UINT32(4, inf.rescateFueraDeTope);
}

/// Si monta, o si la política no formatea (la partición queda intacta), no
/// hace falta rescatar nada.
void test_sin_formateo_no_se_rescata_en_crudo(void) {
    FsGuion fs;
    fs.crudo.assign(16384, 0xFF);
    ponerRegistro(fs, 2 * 4096, registroRescate(7, 1));
    EvidenciaMemoria p;
    core::PoliticaMontaje politica;
    politica.maxRescate = 100;
    core::InformeMontajeFS inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.rescatados.empty());
    fs.fallosAntesDeMontar = 1000;
    fs.montajes = 0;
    politica.formatearSiNoMonta = false;
    inf = core::montarSistemaArchivos(fs, p, 9, politica);
    TEST_ASSERT_TRUE(inf.resultado == ResultadoMontaje::Fallido);
    TEST_ASSERT_TRUE(inf.rescatados.empty());
}

void run_tests_montaje(void) {
    RUN_TEST(test_sin_montaje_rescata_los_registros_validos_antes_de_formatear);
    RUN_TEST(test_rescate_en_crudo_acotado_conserva_los_mas_recientes);
    RUN_TEST(test_sin_formateo_no_se_rescata_en_crudo);
    RUN_TEST(test_sin_montaje_vuelca_el_superbloque_antes_de_formatear);
    RUN_TEST(test_sin_montaje_y_sin_formateo_tambien_vuelca);
    RUN_TEST(test_montaje_correcto_no_vuelca);
    RUN_TEST(test_volcado_con_lectura_fallida_queda_registrado);
    RUN_TEST(test_volcado_que_no_se_guarda_se_informa_y_politica_sin_volcado);
    RUN_TEST(test_volcado_danado_se_marca);
    RUN_TEST(test_comando_volcado_exige_desbloqueo);
    RUN_TEST(test_montaje_que_falla_una_vez_no_formatea);
    RUN_TEST(test_montaje_normal_no_escribe_evidencia);
    RUN_TEST(test_sin_montaje_deja_evidencia_antes_de_formatear);
    RUN_TEST(test_sin_particion_no_se_formatea);
    RUN_TEST(test_politica_sin_formateo_conserva_la_particion);
    RUN_TEST(test_evidencia_acumula_entre_arranques);
}
