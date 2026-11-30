/**
 * Buffer offline FIFO (HU-06), sincronización con acuse lógico (HU-07) y
 * brechas por saturación (HU-48), sobre un almacén en memoria que simula
 * cortes de energía, escrituras parciales y registros corruptos.
 */
#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/ColaLecturas.h"
#include "core/LlenadoBanco.h"
#include "core/MontajeBuffer.h"
#include "core/Payload.h"

using core::EstadoCabeza;
using core::ResultadoEnvio;
using core::ResultadoGuardado;

// ── Dobles de prueba ───────────────────────────────────────────────────────

class AlmacenMemoria : public core::AlmacenSegmentos {
public:
    std::map<uint32_t, std::vector<uint8_t>> segmentos;
    std::map<std::string, std::vector<uint8_t>> meta;
    std::vector<uint8_t> cuarentena;
    size_t libres = 1024 * 1024;
    /// >0: volumen físico de ese tamaño. `bytesLibres` = capacidad − bytes
    /// ocupados (segmentos + cuarentena) y una escritura sin sitio queda
    /// parcial, como en LittleFS lleno. 0: `libres` fijo.
    size_t capacidad = 0;
    int cortarProximaEscritura = -1;  ///< ≥0: la próxima escritura solo graba N bytes
    int cortarProximaCuarentena = -1; ///< ≥0: el próximo anexo a la cuarentena solo graba N bytes
    int anexos = 0;                   ///< llamadas a `anexar`

    /// >0: modela LittleFS por bloques de este tamaño. Cada archivo ocupa
    /// bloques enteros y el directorio de segmentos un par de metadatos
    /// (2 bloques) por cada `archivosPorPar` archivos, como los pares que
    /// LittleFS divide al crecer el directorio y suelta al vaciarse.
    size_t tamBloque = 0;
    size_t archivosPorPar = 50;

    static size_t bloques(size_t bytes, size_t tb) { return (bytes + tb - 1) / tb; }
    size_t bloquesMetadatos(size_t archivos) const {
        const size_t pares = archivos == 0 ? 1 : (archivos + archivosPorPar - 1) / archivosPorPar;
        return 2 * pares;
    }
    size_t ocupados() const {
        if (tamBloque > 0) {
            size_t b = bloques(cuarentena.size(), tamBloque) + bloquesMetadatos(segmentos.size());
            for (const auto& kv : segmentos) b += bloques(kv.second.size(), tamBloque);
            return b * tamBloque;
        }
        size_t n = cuarentena.size();
        for (const auto& kv : segmentos) n += kv.second.size();
        return n;
    }
    /// Cuántos de `n` bytes caben al anexar a un archivo de `tam` bytes
    /// (`archivoNuevo`: crea una entrada más en el directorio de segmentos).
    size_t caben(size_t n, size_t tam = 0, bool archivoNuevo = false) const {
        if (capacidad == 0) return n;
        const size_t usados = ocupados();
        const size_t hay = capacidad > usados ? capacidad - usados : 0;
        if (tamBloque == 0) return n < hay ? n : hay;
        size_t libresB = hay / tamBloque;
        if (archivoNuevo) {
            const size_t extra = bloquesMetadatos(segmentos.size() + 1) - bloquesMetadatos(segmentos.size());
            if (extra > libresB) return 0;
            libresB -= extra;
        }
        const size_t maxBytes = bloques(tam, tamBloque) * tamBloque + libresB * tamBloque - tam;
        return n < maxBytes ? n : maxBytes;
    }

    std::vector<uint32_t> listarSegmentos() override {
        std::vector<uint32_t> ids;
        for (const auto& kv : segmentos) ids.push_back(kv.first);
        return ids;
    }
    size_t tamanoSegmento(uint32_t id) override {
        auto it = segmentos.find(id);
        return it == segmentos.end() ? 0 : it->second.size();
    }
    size_t anexar(uint32_t id, const uint8_t* d, size_t n) override {
        anexos++;
        size_t aEscribir = n;
        if (cortarProximaEscritura >= 0) {
            aEscribir = (size_t)cortarProximaEscritura < n ? (size_t)cortarProximaEscritura : n;
            cortarProximaEscritura = -1;
        }
        auto existe = segmentos.find(id);
        aEscribir = caben(aEscribir, existe == segmentos.end() ? 0 : existe->second.size(), existe == segmentos.end());
        if (aEscribir == 0 && existe == segmentos.end()) return 0;
        auto& v = segmentos[id];
        v.insert(v.end(), d, d + aEscribir);
        return aEscribir;
    }
    bool leer(uint32_t id, size_t off, uint8_t* d, size_t n) override {
        auto it = segmentos.find(id);
        if (it == segmentos.end() || off + n > it->second.size()) return false;
        for (size_t i = 0; i < n; ++i) d[i] = it->second[off + i];
        return true;
    }
    bool borrarSegmento(uint32_t id) override { return segmentos.erase(id) > 0; }
    bool leerMeta(const char* nombre, uint8_t* d, size_t n) override {
        auto it = meta.find(nombre);
        if (it == meta.end() || it->second.size() != n) return false;
        for (size_t i = 0; i < n; ++i) d[i] = it->second[i];
        return true;
    }
    bool escribirMeta(const char* nombre, const uint8_t* d, size_t n) override {
        meta[nombre] = std::vector<uint8_t>(d, d + n);
        return true;
    }
    size_t tamanoCuarentena() override { return cuarentena.size(); }
    size_t anexarCuarentena(const uint8_t* d, size_t n) override {
        if (cortarProximaCuarentena >= 0) {
            if ((size_t)cortarProximaCuarentena < n) n = (size_t)cortarProximaCuarentena;
            cortarProximaCuarentena = -1;
        }
        n = caben(n, cuarentena.size());
        cuarentena.insert(cuarentena.end(), d, d + n);
        return n;
    }
    bool leerCuarentena(size_t off, uint8_t* d, size_t n) override {
        if (off + n > cuarentena.size()) return false;
        for (size_t i = 0; i < n; ++i) d[i] = cuarentena[off + i];
        return true;
    }
    size_t bytesLibres() override {
        if (capacidad == 0) return libres;
        return capacidad > ocupados() ? capacidad - ocupados() : 0;
    }
};

class PerdidasMemoria : public core::PersistenciaPerdidas {
public:
    core::EstadoPerdidas guardado;
    bool hay = false;
    int escrituras = 0;
    bool cargar(core::EstadoPerdidas& e) override {
        if (!hay) return false;
        e = guardado;
        return true;
    }
    bool guardar(const core::EstadoPerdidas& e) override {
        guardado = e;
        hay = true;
        escrituras++;
        return true;
    }
};

/// Devuelve los resultados del guion en orden; agotado, `porDefecto`.
class TransmisorGuion : public core::Transmisor {
public:
    std::vector<ResultadoEnvio> guion;
    ResultadoEnvio porDefecto = ResultadoEnvio::Confirmado;
    std::vector<uint32_t> enviados;
    std::string motivo;  ///< lo que devuelve `motivoRechazo()`
    size_t i = 0;
    ResultadoEnvio enviar(const core::RegistroLectura& r) override {
        enviados.push_back(r.seqNo);
        return i < guion.size() ? guion[i++] : porDefecto;
    }
    std::string motivoRechazo() const override { return motivo; }
    bool haySello = false;    ///< `selloPublicado` devuelve `sello` para cualquier registro
    core::SelloTiempo sello;
    bool selloPublicado(uint32_t, uint32_t, core::SelloTiempo& s) const override {
        if (haySello) s = sello;
        return haySello;
    }
};

static core::RegistroLectura lectura(uint32_t seq, uint32_t boot = 1) {
    core::RegistroLectura r;
    r.bootId = boot;
    r.seqNo = seq;
    r.uptimeS = seq * 30;
    r.capturadoEpoch = 1790350200u + seq * 30;
    r.poner(core::BANDERA_TIEMPO_SNTP, true);
    core::fijarDS18B20(r, core::LecturaSensor::ok(4.0f + (float)(seq % 4)));
    core::LecturaSHT31 sht;
    sht.temperatura = core::LecturaSensor::ok(22.0f);
    sht.humedad = core::LecturaSensor::ok(55.0f);
    core::fijarSHT31(r, sht);
    return r;
}

static core::ConfigCola config(uint32_t porSegmento, uint32_t maxSegmentos) {
    core::ConfigCola c;
    c.registrosPorSegmento = porSegmento;
    c.maxSegmentos = maxSegmentos;
    c.reservaBytesLibres = 0;
    return c;
}

static void guardarN(core::ColaLecturas& cola, uint32_t desde, uint32_t hasta) {
    for (uint32_t s = desde; s <= hasta; ++s) {
        TEST_ASSERT_TRUE(cola.guardar(lectura(s)) == ResultadoGuardado::Guardado);
    }
}

// ── Pruebas ────────────────────────────────────────────────────────────────

void test_fifo_estricto_entre_segmentos(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 7);
    TEST_ASSERT_EQUAL_UINT32(3, cola.segmentos());
    TEST_ASSERT_EQUAL_UINT32(7, cola.pendientes());

    TransmisorGuion tx;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(7, r.confirmados);
    TEST_ASSERT_EQUAL_UINT32(7, (uint32_t)tx.enviados.size());
    for (uint32_t k = 0; k < 7; ++k) TEST_ASSERT_EQUAL_UINT32(k + 1, tx.enviados[k]);
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
    // Los segmentos llenos y con acuse completo se borraron; el abierto sigue.
    TEST_ASSERT_EQUAL_UINT32(1, cola.segmentos());
}

/// REGLA DE ORO: sin acuse lógico (p. ej. hubo PUBACK pero el backend no
/// confirmó el COMMIT) no se borra nada y el drenaje se detiene.
void test_sin_acuse_logico_no_se_borra_nada(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 7);

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Fallo;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_TRUE(r.detenido);
    TEST_ASSERT_EQUAL_INT(0, r.confirmados);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)tx.enviados.size());  // se detuvo en el primero
    TEST_ASSERT_EQUAL_UINT32(7, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)a.segmentos.size());
}

/// HU-07 esc. 2: tras una caída a mitad de la sincronización se reanuda desde
/// el primer registro SIN acuse, no desde el principio ni saltándose ninguno.
void test_reanuda_desde_el_ultimo_confirmado(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 6);

    TransmisorGuion tx1;
    tx1.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Confirmado, ResultadoEnvio::SinConexion};
    core::drenar(cola, tx1, 100);
    TEST_ASSERT_EQUAL_UINT32(4, cola.pendientes());

    TransmisorGuion tx2;
    core::drenar(cola, tx2, 100);
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)tx2.enviados.size());
    TEST_ASSERT_EQUAL_UINT32(3, tx2.enviados[0]);  // el no acusado se reenvía
    TEST_ASSERT_EQUAL_UINT32(6, tx2.enviados[3]);
}

void test_aviso_80_por_ciento_una_vez_y_se_rearma(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));  // capacidad 100
    cola.montar();
    uint8_t pct = 0;

    guardarN(cola, 1, 79);
    TEST_ASSERT_FALSE(cola.consumirAvisoOcupacion(pct));
    guardarN(cola, 80, 80);
    TEST_ASSERT_TRUE(cola.consumirAvisoOcupacion(pct));
    TEST_ASSERT_EQUAL_UINT8(80, pct);
    guardarN(cola, 81, 85);
    TEST_ASSERT_FALSE(cola.consumirAvisoOcupacion(pct));  // una sola vez

    TransmisorGuion tx;
    core::drenar(cola, tx, 30);  // libera 3 segmentos → 55 %
    TEST_ASSERT_TRUE(cola.ocupacionPct() < 70);
    guardarN(cola, 86, 110);
    TEST_ASSERT_TRUE(cola.consumirAvisoOcupacion(pct));  // se rearmó
}

/// HU-06 esc. 3 / HU-48 esc. 2: al 100 % se preservan las lecturas antiguas,
/// la nueva no entra y la pérdida queda contada y persistida con su periodo.
void test_saturacion_preserva_antiguas_y_cuenta_perdidas(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(2, 3));  // capacidad 6
    cola.montar();
    guardarN(cola, 1, 6);
    TEST_ASSERT_EQUAL_UINT8(100, cola.ocupacionPct());

    for (uint32_t s = 7; s <= 9; ++s) {
        TEST_ASSERT_TRUE(cola.guardar(lectura(s)) == ResultadoGuardado::SaturadoNoAlmacenado);
    }
    TEST_ASSERT_EQUAL_UINT32(6, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(3, p.guardado.total);  // persistido fuera de LittleFS
    TEST_ASSERT_TRUE(p.guardado.episodioAbierto);
    TEST_ASSERT_EQUAL_UINT32(7, p.guardado.desdeSeq);
    TEST_ASSERT_EQUAL_UINT32(9, p.guardado.hastaSeq);

    // La más antigua sigue intacta: nada se sobrescribió.
    core::RegistroLectura cabeza;
    uint8_t bruto[core::TAM_REGISTRO];
    TEST_ASSERT_TRUE(cola.leerCabeza(cabeza, bruto) == EstadoCabeza::Ok);
    TEST_ASSERT_EQUAL_UINT32(1, cabeza.seqNo);

    core::EstadoPerdidas e;
    TEST_ASSERT_TRUE(cola.consumirAvisoPerdidas(e));
    TEST_ASSERT_EQUAL_UINT32(3, e.episodio);

    // Al volver la conexión se libera espacio y el episodio se cierra.
    TransmisorGuion tx;
    core::drenar(cola, tx, 100);
    TEST_ASSERT_TRUE(cola.guardar(lectura(10)) == ResultadoGuardado::Guardado);
    TEST_ASSERT_TRUE(cola.consumirAvisoPerdidas(e));
    TEST_ASSERT_FALSE(e.episodioAbierto);
    TEST_ASSERT_EQUAL_UINT32(3, e.total);
    TEST_ASSERT_EQUAL_UINT32(9, e.hastaSeq);
}

void test_reinicio_recupera_pendientes_y_cursor(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    {
        core::ColaLecturas cola(a, p, config(2, 10));
        cola.montar();
        guardarN(cola, 1, 5);
        TransmisorGuion tx;
        tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Confirmado,
                    ResultadoEnvio::Confirmado, ResultadoEnvio::Fallo};
        core::drenar(cola, tx, 100);
        TEST_ASSERT_EQUAL_UINT32(2, cola.pendientes());
    }
    // "Corte de energía": nueva instancia sobre el mismo almacén.
    core::ColaLecturas cola(a, p, config(2, 10));
    const core::InformeMontaje inf = cola.montar();
    TEST_ASSERT_FALSE(inf.cursorReconstruido);
    TEST_ASSERT_EQUAL_UINT32(2, inf.pendientes);
    core::RegistroLectura r;
    uint8_t bruto[core::TAM_REGISTRO];
    TEST_ASSERT_TRUE(cola.leerCabeza(r, bruto) == EstadoCabeza::Ok);
    TEST_ASSERT_EQUAL_UINT32(4, r.seqNo);
}

/// HU-06 esc. 2: un corte a mitad de escritura deja una cola parcial. Se
/// recuperan los registros completos, se ignora solo lo incompleto y ningún
/// registro nuevo queda desalineado detrás.
void test_corte_a_mitad_de_escritura(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    {
        core::ColaLecturas cola(a, p, config(10, 10));
        cola.montar();
        guardarN(cola, 1, 3);
        a.cortarProximaEscritura = 17;
        TEST_ASSERT_TRUE(cola.guardar(lectura(4)) == ResultadoGuardado::ErrorEscritura);
        TEST_ASSERT_EQUAL_UINT32(1, cola.perdidas().total);  // tampoco es silenciosa
    }
    core::ColaLecturas cola(a, p, config(10, 10));
    const core::InformeMontaje inf = cola.montar();
    TEST_ASSERT_EQUAL_UINT32(1, inf.segmentosConColaParcial);
    TEST_ASSERT_EQUAL_UINT32(17, inf.bytesParcialesIgnorados);
    TEST_ASSERT_EQUAL_UINT32(3, inf.pendientes);

    guardarN(cola, 5, 5);  // va a un segmento nuevo
    TEST_ASSERT_EQUAL_UINT32(2, cola.segmentos());
    TransmisorGuion tx;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(4, r.confirmados);
    TEST_ASSERT_EQUAL_INT(0, r.corruptos);
    TEST_ASSERT_EQUAL_UINT32(5, tx.enviados[3]);
}

void test_registro_corrupto_va_a_cuarentena_sin_bloquear(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 3);
    a.segmentos.begin()->second[core::TAM_REGISTRO + 10] ^= 0xFF;  // daña el 2.º

    TransmisorGuion tx;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(1, r.corruptos);
    TEST_ASSERT_EQUAL_INT(2, r.confirmados);
    TEST_ASSERT_EQUAL_UINT32(1, tx.enviados[0]);
    TEST_ASSERT_EQUAL_UINT32(3, tx.enviados[1]);  // el corrupto nunca se publicó
    TEST_ASSERT_EQUAL_UINT32(core::TAM_ENTRADA_CUARENTENA, (uint32_t)a.cuarentena.size());
    TEST_ASSERT_EQUAL_UINT8((uint8_t)core::MotivoCuarentena::CrcInvalido, a.cuarentena[0]);
    TEST_ASSERT_EQUAL_UINT32(1, cola.cuarentenados());
}

/// Un rechazo permanente del backend no se borra: se conserva en cuarentena
/// y el FIFO sigue con las lecturas válidas.
void test_rechazado_por_backend_va_a_cuarentena(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 3);

    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Rechazado, ResultadoEnvio::Invalido};
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(1, r.rechazados);
    TEST_ASSERT_EQUAL_INT(1, r.invalidos);
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(2 * core::TAM_ENTRADA_CUARENTENA, (uint32_t)a.cuarentena.size());
    TEST_ASSERT_EQUAL_UINT8((uint8_t)core::MotivoCuarentena::RechazadoBackend, a.cuarentena[0]);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)core::MotivoCuarentena::PayloadInvalido,
                            a.cuarentena[core::TAM_ENTRADA_CUARENTENA]);

    core::RegistroLectura copia;
    TEST_ASSERT_TRUE(core::decodificarRegistro(&a.cuarentena[4], copia));
    TEST_ASSERT_EQUAL_UINT32(2, copia.seqNo);  // copia íntegra del registro rechazado
}

/// HU-07 esc. 1: con la cuarentena llena, un rechazo del backend NO detiene la
/// FIFO (antes el drenaje se retenía y bloqueaba a los válidos de detrás). El
/// registro se conserva en el desborde de la cuarentena mientras quede espacio
/// físico; solo cuando ya no cabe se descarta, con evidencia persistente
/// (contador en NVS y la identidad del último descartado) y sin disparar el
/// aviso de saturación.
void test_rechazo_con_cuarentena_llena_va_al_desborde_sin_bloquear(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.maxRegistrosCuarentena = 2;
    c.retenerSinEspacio = false;  // alternativa previa: descartar con evidencia
    c.tamBloqueFs = 1;  // volumen simulado con resolución de byte
    // Volumen = cola nominal (10 × 10 × 40 B, con sus metadatos: a resolución
    // de byte, BLOQUES_METADATOS_LITTLEFS bytes) + sitio para 4 entradas.
    a.capacidad = 10 * 10 * core::TAM_REGISTRO + core::BLOQUES_METADATOS_LITTLEFS + 4 * core::TAM_ENTRADA_CUARENTENA;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 6);

    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado,
                ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado, ResultadoEnvio::Confirmado};
    tx.motivo = "payload_rechazado";
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);  // la FIFO no se bloquea
    TEST_ASSERT_TRUE(r.cuarentenaLlena);
    TEST_ASSERT_EQUAL_INT(5, r.rechazados);
    TEST_ASSERT_EQUAL_INT(1, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_INT(1, r.confirmados);  // el válido de detrás llegó
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());

    // 2 en la cuarentena nominal + 2 en el desborde; el 5.º ya no cupo.
    TEST_ASSERT_EQUAL_UINT32(4 * core::TAM_ENTRADA_CUARENTENA, (uint32_t)a.cuarentena.size());
    TEST_ASSERT_EQUAL_UINT32(4, cola.entradasCuarentena());
    TEST_ASSERT_EQUAL_UINT32(2, cola.cuarentenaEnDesborde());
    TEST_ASSERT_EQUAL_UINT32(1, cola.cuarentenaDesbordada());

    // Evidencia contable persistente, con la identidad del descartado.
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.descarteBoot);
    TEST_ASSERT_EQUAL_UINT32(5, p.guardado.descarteSeq);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)core::MotivoCuarentena::RechazadoBackend, p.guardado.descarteMotivo);
    core::EstadoPerdidas e;
    TEST_ASSERT_FALSE(cola.consumirAvisoPerdidas(e));  // no es una saturación del buffer
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.total);
}

/// HU-07 esc. 1: el desborde solo usa espacio que la cola no necesita: sin la
/// reserva libre del sistema de archivos el registro no entra en el desborde
/// (se cuenta), aunque la cuarentena nominal sí lo admita.
void test_desborde_de_cuarentena_respeta_la_reserva_libre(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.maxRegistrosCuarentena = 1;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 3);
    c.reservaBytesLibres = 16 * 1024;
    c.retenerSinEspacio = false;  // alternativa previa: descartar con evidencia
    core::ColaLecturas conReserva(a, p, c);
    conReserva.montar();
    a.libres = 1000;

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    const core::ResumenDrenaje r = core::drenar(conReserva, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_UINT32(1, conReserva.entradasCuarentena());  // la nominal
    TEST_ASSERT_EQUAL_INT(2, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(3, p.guardado.descarteSeq);
}

/// HU-06 esc. 2 / HU-07 esc. 1: un registro corrupto con la cuarentena
/// nominal llena tampoco se descarta: va al desborde.
void test_corrupto_con_cuarentena_llena_va_al_desborde(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.maxRegistrosCuarentena = 1;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 3);
    a.segmentos.begin()->second[core::TAM_REGISTRO + 10] ^= 0xFF;  // daña el 2.º

    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado};
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(1, r.corruptos);
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(2, cola.entradasCuarentena());
    TEST_ASSERT_EQUAL_UINT8((uint8_t)core::MotivoCuarentena::CrcInvalido,
                            a.cuarentena[core::TAM_ENTRADA_CUARENTENA]);
    TEST_ASSERT_EQUAL_UINT32(0, cola.cuarentenaDesbordada());
}

/// HU-07 esc. 1: la cuarentena conserva el registro, su identidad y el motivo
/// que dio el backend (el `estado` del acuse), no solo un motivo genérico.
void test_cuarentena_guarda_el_motivo_del_backend(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 2);

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    tx.motivo = "dispositivo_no_autorizado";
    core::drenar(cola, tx, 1);
    tx.porDefecto = ResultadoEnvio::Invalido;
    tx.motivo = "sht31 incoherente\"x";  // se sanea: nada fuera de [A-Za-z0-9_.:-]
    core::drenar(cola, tx, 1);
    TEST_ASSERT_EQUAL_UINT32(2, cola.entradasCuarentena());

    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(0, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.integra);
    TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::RechazadoBackend);
    TEST_ASSERT_EQUAL_STRING("dispositivo_no_autorizado", e.detalle.c_str());
    core::RegistroLectura copia;
    TEST_ASSERT_TRUE(core::decodificarRegistro(e.registro, copia));
    TEST_ASSERT_EQUAL_UINT32(1, copia.bootId);
    TEST_ASSERT_EQUAL_UINT32(1, copia.seqNo);

    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(1, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::PayloadInvalido);
    TEST_ASSERT_EQUAL_STRING("sht31_incoherente_x", e.detalle.c_str());
    TEST_ASSERT_FALSE(cola.leerEntradaCuarentena(2, entrada));
}

/// HU-07 esc. 1: una escritura parcial en la cuarentena (volumen lleno o
/// error de escritura) no desalinea las entradas siguientes: la parcial se
/// rellena hasta 96 B y queda marcada como no íntegra; el registro no se
/// pierde: queda retenido en su segmento (ADR-02). Las de detrás se leen con
/// su identidad y su motivo.
void test_escritura_parcial_en_cuarentena_no_desalinea_las_siguientes(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 3);
    a.cortarProximaCuarentena = 50;

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    tx.motivo = "payload_rechazado";
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_INT(1, r.retenidosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)(a.cuarentena.size() % core::TAM_ENTRADA_CUARENTENA));
    TEST_ASSERT_EQUAL_UINT32(3, cola.entradasCuarentena());

    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(0, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_FALSE(e.integra);  // la parcial se ve dañada, no se oculta
    for (uint32_t i = 1; i <= 2; ++i) {
        TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(i, entrada));
        TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
        TEST_ASSERT_TRUE(e.integra);
        TEST_ASSERT_EQUAL_STRING("payload_rechazado", e.detalle.c_str());
        core::RegistroLectura copia;
        TEST_ASSERT_TRUE(core::decodificarRegistro(e.registro, copia));
        TEST_ASSERT_EQUAL_UINT32(i + 1, copia.seqNo);
    }
}

/// HU-07 esc. 1: el contador de descartados sin espacio es persistente.
void test_descartes_de_cuarentena_sobreviven_al_reinicio(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.maxRegistrosCuarentena = 0;
    c.retenerSinEspacio = false;  // alternativa previa: descartar con evidencia
    a.libres = 0;  // sin ningún espacio: ni nominal ni desborde
    {
        core::ColaLecturas cola(a, p, c);
        cola.montar();
        guardarN(cola, 1, 2);
        TransmisorGuion tx;
        tx.porDefecto = ResultadoEnvio::Rechazado;
        core::drenar(cola, tx, 100);
        TEST_ASSERT_EQUAL_UINT32(2, cola.cuarentenaDesbordada());
    }
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    TEST_ASSERT_EQUAL_UINT32(2, cola.cuarentenaDesbordada());
    core::EstadoPerdidas e;
    TEST_ASSERT_FALSE(cola.consumirAvisoPerdidas(e));
}

/// HU-07 esc. 3: lecturas de un arranque que nunca tuvo SNTP, drenadas en un
/// arranque posterior ya sincronizado. Salen en el orden de captura y SIN hora
/// (no se retrofechan con la base de otro arranque); `uptime_s` y `boot_id`
/// viajan para que el backend las reancle si ese arranque llega a sincronizar.
void test_lecturas_sin_hora_de_un_arranque_previo_salen_en_orden_y_sin_hora(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(4, 10));
    cola.montar();
    for (uint32_t s = 1; s <= 6; ++s) {  // arranque 7, sin SNTP
        core::RegistroLectura r = lectura(s, 7);
        r.poner(core::BANDERA_TIEMPO_SNTP, false);
        r.capturadoEpoch = 0;
        TEST_ASSERT_TRUE(cola.guardar(r) == ResultadoGuardado::Guardado);
    }
    for (uint32_t s = 1; s <= 2; ++s) {  // arranque 8, con SNTP
        TEST_ASSERT_TRUE(cola.guardar(lectura(s, 8)) == ResultadoGuardado::Guardado);
    }
    core::BaseTiempo base;
    base.fijar(8, 1790350200u, 100);  // la base vigente es del arranque 8

    std::vector<std::pair<uint32_t, uint32_t>> orden;
    std::vector<std::string> jsons;
    for (;;) {
        core::RegistroLectura r;
        uint8_t bruto[core::TAM_REGISTRO];
        if (cola.leerCabeza(r, bruto) != EstadoCabeza::Ok) break;
        orden.push_back({r.bootId, r.seqNo});
        jsons.push_back(core::serializarTelemetria(r, "ESP32_FARMACIA_01", base));
        cola.confirmarCabeza();
    }
    TEST_ASSERT_EQUAL_UINT32(8, (uint32_t)orden.size());
    for (uint32_t i = 0; i < 6; ++i) {
        TEST_ASSERT_EQUAL_UINT32(7, orden[i].first);
        TEST_ASSERT_EQUAL_UINT32(i + 1, orden[i].second);
        TEST_ASSERT_TRUE(jsons[i].find("\"captured_at\":null") != std::string::npos);
        TEST_ASSERT_TRUE(jsons[i].find("\"time_quality\":\"unsynced\"") != std::string::npos);
        TEST_ASSERT_TRUE(jsons[i].find("\"uptime_s\":") != std::string::npos);
    }
    TEST_ASSERT_EQUAL_UINT32(8, orden[6].first);
    TEST_ASSERT_TRUE(jsons[6].find("\"time_quality\":\"sntp_synced\"") != std::string::npos);
}

// ── HU-07 esc. 1 / ADR-02: sin espacio, la cabeza se RETIENE, no se descarta ──

/// Config sin ningún espacio para la cuarentena (ni nominal ni desborde).
static core::ConfigCola configSinEspacio(uint32_t porSegmento, uint32_t maxSegmentos) {
    core::ConfigCola c = config(porSegmento, maxSegmentos);
    c.maxRegistrosCuarentena = 0;
    return c;
}

/// Un `rejected` (o un corrupto) sin sitio en la cuarentena ni en su desborde
/// se queda en su segmento: la FIFO sigue (el cursor avanza) y el registro no
/// se borra. El segmento consumido no se libera mientras lo retenga.
void test_rechazo_sin_espacio_se_retiene_en_su_segmento_y_la_fifo_sigue(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
    cola.montar();
    guardarN(cola, 1, 15);  // segmento 1 lleno (1-10) y segmento 2 abierto (11-15)
    a.segmentos[1][2 * core::TAM_REGISTRO + 10] ^= 0xFF;  // daña el seq 3

    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado};  // seq 1 y 2
    tx.motivo = "lectura_invalida";
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_INT(2, r.rechazados);
    TEST_ASSERT_EQUAL_INT(1, r.corruptos);
    TEST_ASSERT_EQUAL_INT(3, r.retenidosSinEspacio);
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_INT(12, r.confirmados);  // los válidos de detrás llegaron
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());

    TEST_ASSERT_EQUAL_UINT32(3, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(1, cola.segmentosRetenidos());
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)a.segmentos.count(1));  // no se borró
    TEST_ASSERT_EQUAL_UINT32(0, cola.cuarentenaDesbordada());
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.cuarentenaDescartados);

    // Se exporta como una entrada de cuarentena: registro, identidad y motivo.
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::RechazadoBackend);
    TEST_ASSERT_TRUE(e.integra);
    core::RegistroLectura r1;
    TEST_ASSERT_TRUE(core::decodificarRegistro(e.registro, r1));
    TEST_ASSERT_EQUAL_UINT32(1, r1.seqNo);
    TEST_ASSERT_TRUE(cola.leerRetenido(2, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::CrcInvalido);
    TEST_ASSERT_FALSE(cola.leerRetenido(3, entrada));
    TEST_ASSERT_EQUAL_STRING("", e.detalle.c_str());  // un corrupto no tiene motivo del backend
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    const std::string j = core::exportarEntradaCuarentena(0, entrada, sizeof(entrada));
    TEST_ASSERT_TRUE(j.find("\"detalle\":\"lectura_invalida\"") != std::string::npos);
}

/// Tras un reinicio los retenidos siguen en flash y no vuelven a la FIFO.
void test_retenidos_sobreviven_al_reinicio_y_no_se_reenvian(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    {
        core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
        cola.montar();
        guardarN(cola, 1, 12);
        TransmisorGuion tx;
        tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Rechazado};  // retiene el seq 2
        core::drenar(cola, tx, 100);
        TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    }
    core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
    const core::InformeMontaje inf = cola.montar();
    TEST_ASSERT_EQUAL_UINT32(0, inf.pendientes);
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)a.segmentos.count(1));
    TransmisorGuion tx;
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)tx.enviados.size());
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)entrada[4 + 8]);  // seq_no del registro retenido
}

/// Cuando vuelve a haber sitio, el drenaje pasa los retenidos a la cuarentena
/// y libera el segmento.
void test_retenidos_pasan_a_cuarentena_cuando_hay_espacio(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
    cola.montar();
    guardarN(cola, 1, 12);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado};
    tx.motivo = "lectura_invalida";
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(2, cola.retenidosEnCola());

    a.libres = 1024 * 1024;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(2, r.retenidosMigrados);
    TEST_ASSERT_EQUAL_UINT32(0, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(0, cola.segmentosRetenidos());
    TEST_ASSERT_EQUAL_UINT32(2, cola.entradasCuarentena());
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.segmentos.count(1));  // liberado
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(&a.cuarentena[0], core::TAM_ENTRADA_CUARENTENA, e));
    TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::RechazadoBackend);
    TEST_ASSERT_EQUAL_STRING("lectura_invalida", e.detalle.c_str());
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)e.registro[8]);
}

/// La cadena de frío tiene prioridad: el segmento retenido conserva sus
/// registros mientras la cola no necesite su sitio; cuando una lectura nueva
/// lo necesita, se borra y sus retenidos quedan contados en NVS con identidad.
void test_segmento_retenido_cede_su_sitio_solo_cuando_hace_falta(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = configSinEspacio(10, 3);  // 30 posiciones
    c.tamBloqueFs = 1;
    // Sitio para segmentos nuevos (400 B + 2), no para el desborde, que exige
    // además los bytes comprometidos de la cola.
    a.libres = 500;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 10);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado};
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(1, cola.segmentosRetenidos());

    guardarN(cola, 11, 30);  // dos segmentos nuevos: el retenido aún no estorba
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.cuarentenaDescartados);

    // El tercero necesita su posición: la lectura entra y el retenido se cuenta.
    TEST_ASSERT_TRUE(cola.guardar(lectura(31)) == ResultadoGuardado::Guardado);
    TEST_ASSERT_EQUAL_UINT32(0, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosDesalojados());
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.descarteSeq);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.segmentos.count(1));
    guardarN(cola, 32, 40);
    TEST_ASSERT_EQUAL_UINT32(30, cola.pendientes());  // capacidad nominal intacta
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.total);
}

/// Tope de segmentos retenidos (configurable): pasado el tope vuelve el
/// descarte con evidencia persistente; la FIFO tampoco se detiene.
void test_tope_de_segmentos_retenidos_vuelve_al_descarte_con_evidencia(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ConfigCola c = configSinEspacio(5, 10);
    c.maxSegmentosRetenidos = 1;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 10);  // segmentos 1 (1-5) y 2 (6-10)
    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_INT(5, r.retenidosSinEspacio);   // todo el segmento 1
    TEST_ASSERT_EQUAL_INT(5, r.descartadosSinEspacio); // el segmento 2 ya no
    TEST_ASSERT_EQUAL_UINT32(5, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(10, p.guardado.descarteSeq);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)a.segmentos.count(1));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.segmentos.count(2));
}

/// HU-06 esc. 3 (opcional de la matriz): el descarte de cuarentena deja en NVS
/// el RANGO afectado, no solo el último. Un segmento retenido que cede su sitio
/// descarta varios a la vez: primero, último y cuántos.
void test_desalojo_de_retenidos_guarda_el_rango_en_nvs(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = configSinEspacio(10, 3);
    c.tamBloqueFs = 1;
    a.libres = 500;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 10);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Rechazado, ResultadoEnvio::Confirmado,
                ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado};
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(3, cola.retenidosEnCola());  // seq 2, 4 y 5
    guardarN(cola, 11, 31);  // el tercer segmento nuevo necesita el sitio del retenido
    TEST_ASSERT_EQUAL_UINT32(0, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(3, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.descarteDesdeBoot);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.descarteDesdeSeq);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.descarteBoot);
    TEST_ASSERT_EQUAL_UINT32(5, p.guardado.descarteSeq);
    TEST_ASSERT_EQUAL_UINT32(3, p.guardado.descarteLote);
}

/// Un descarte suelto (tope de retenidos) es un rango de uno.
void test_descarte_suelto_es_un_rango_de_uno(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ConfigCola c = configSinEspacio(5, 10);
    c.retenerSinEspacio = false;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 3);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Rechazado};
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.descarteDesdeSeq);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.descarteSeq);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.descarteLote);
}

/// Transmisor que rechaza todo con un motivo distinto por envío.
class TransmisorMotivos : public core::Transmisor {
public:
    std::vector<std::string> motivos;
    size_t i = 0;
    std::string ultimo;
    core::ResultadoEnvio enviar(const core::RegistroLectura&) override {
        ultimo = i < motivos.size() ? motivos[i] : std::string("otro");
        ++i;
        return ResultadoEnvio::Rechazado;
    }
    std::string motivoRechazo() const override { return ultimo; }
};

/// HU-07 esc. 1 («conservando payload, identidad y motivo»): un retenido
/// conserva el motivo del backend y la hora con la que salió, en la
/// exportación, tras un reinicio y al pasar luego a la cuarentena.
void test_retenido_conserva_motivo_del_backend_y_hora_publicada(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    {
        core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
        cola.montar();
        guardarN(cola, 1, 12);
        TransmisorGuion tx;
        tx.guion = {ResultadoEnvio::Rechazado, ResultadoEnvio::Rechazado};
        tx.motivo = "dispositivo_no_autorizado";
        tx.haySello = true;
        tx.sello.calidad = core::CalidadTiempo::Retrofechado;  // no es la época del registro
        tx.sello.epoch = 1790999999u;
        core::drenar(cola, tx, 100);
        TEST_ASSERT_EQUAL_UINT32(2, cola.retenidosEnCola());
    }
    core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
    cola.montar();
    TEST_ASSERT_EQUAL_UINT32(2, cola.retenidosEnCola());
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    for (uint32_t k = 0; k < 2; ++k) {
        TEST_ASSERT_TRUE(cola.leerRetenido(k, entrada));
        TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
        TEST_ASSERT_TRUE(e.integra);
        TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::RechazadoBackend);
        TEST_ASSERT_EQUAL_STRING("dispositivo_no_autorizado", e.detalle.c_str());
        TEST_ASSERT_TRUE(e.haySello);
        TEST_ASSERT_TRUE(e.sello.calidad == core::CalidadTiempo::Retrofechado);
        TEST_ASSERT_EQUAL_UINT32(1790999999u, e.sello.epoch);
        TEST_ASSERT_EQUAL_UINT32(k + 1, (uint32_t)e.registro[8]);
    }

    a.libres = 1024 * 1024;
    TransmisorGuion tx;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT(2, r.retenidosMigrados);
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(&a.cuarentena[0], core::TAM_ENTRADA_CUARENTENA, e));
    TEST_ASSERT_EQUAL_STRING("dispositivo_no_autorizado", e.detalle.c_str());
    TEST_ASSERT_TRUE(e.haySello);
    TEST_ASSERT_EQUAL_UINT32(1790999999u, e.sello.epoch);
    const std::string j = core::exportarEntradaCuarentena(0, &a.cuarentena[0], core::TAM_ENTRADA_CUARENTENA);
    TEST_ASSERT_TRUE(j.find("\"time_quality\":\"sntp_backfilled\"") != std::string::npos);
}

/// Una lectura con SNTP sale con su propia época: el retenido la reconstruye
/// del registro y conserva la calidad.
void test_retenido_con_hora_de_captura_la_conserva(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ColaLecturas cola(a, p, configSinEspacio(10, 10));
    cola.montar();
    guardarN(cola, 1, 3);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado};
    tx.motivo = "fuera_de_rango";
    tx.haySello = true;
    tx.sello.calidad = core::CalidadTiempo::Sincronizado;
    tx.sello.epoch = lectura(1).capturadoEpoch;
    core::drenar(cola, tx, 100);
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_EQUAL_STRING("fuera_de_rango", e.detalle.c_str());
    TEST_ASSERT_TRUE(e.sello.calidad == core::CalidadTiempo::Sincronizado);
    TEST_ASSERT_EQUAL_UINT32(lectura(1).capturadoEpoch, e.sello.epoch);
}

/// Con más motivos distintos que entradas del diccionario de retenidos, el
/// registro igual se retiene (no se descarta) y conserva su categoría; el
/// detalle se marca como no conservado. Al liberarse, el diccionario se reusa.
void test_retenidos_con_diccionario_lleno_no_se_descartan(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    const uint32_t n = core::MAX_DESCRIPTORES_RETENIDOS + 2;
    core::ColaLecturas cola(a, p, configSinEspacio(20, 10));
    cola.montar();
    guardarN(cola, 1, n);
    TransmisorMotivos tx;
    for (uint32_t k = 0; k < n; ++k) tx.motivos.push_back("motivo_" + std::to_string(k));
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_INT((int)n, r.retenidosSinEspacio);
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(n, cola.retenidosEnCola());
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    for (uint32_t k = 0; k < n; ++k) {
        TEST_ASSERT_TRUE(cola.leerRetenido(k, entrada));
        TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
        TEST_ASSERT_TRUE(e.motivo == core::MotivoCuarentena::RechazadoBackend);
        if (k < core::MAX_DESCRIPTORES_RETENIDOS) {
            TEST_ASSERT_EQUAL_STRING(("motivo_" + std::to_string(k)).c_str(), e.detalle.c_str());
        } else {
            TEST_ASSERT_EQUAL_STRING("retenido_sin_detalle", e.detalle.c_str());
        }
    }
    // Se liberan todos (hay sitio otra vez): el diccionario queda libre.
    a.libres = 1024 * 1024;
    TransmisorGuion ok;
    core::drenar(cola, ok, 100);
    core::drenar(cola, ok, 100);
    TEST_ASSERT_EQUAL_UINT32(0, cola.retenidosEnCola());
    a.libres = 0;
    guardarN(cola, 100, 100);
    TransmisorMotivos tx2;
    tx2.motivos = {"motivo_nuevo"};
    core::drenar(cola, tx2, 100);
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_EQUAL_STRING("motivo_nuevo", e.detalle.c_str());
}

/// HU-07 esc. 1 (comando `cuarentena` de la consola): cada entrada se exporta
/// en una línea JSON con motivo, motivo del backend, identidad y el registro
/// íntegro en hexadecimal; una entrada dañada se marca, no se oculta. También
/// se leen las entradas v1 (44 B, sin motivo del backend) de firmware previo.
void test_exportar_entrada_de_cuarentena(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 2);
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Rechazado};
    tx.motivo = "payload_rechazado";
    core::drenar(cola, tx, 100);

    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(0, entrada));
    const std::string linea = core::exportarEntradaCuarentena(7, entrada, sizeof(entrada));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"i\":7"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"version\":2"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"motivo\":\"rechazado_backend\""));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"detalle\":\"payload_rechazado\""));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"integra\":true"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"boot_id\":1"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"seq_no\":2"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"registro_valido\":true"));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"registro\":\"5452"));  // 'T''R' en hex

    entrada[50] ^= 0xFF;  // daño dentro del motivo: el CRC de la entrada lo delata
    const std::string danada = core::exportarEntradaCuarentena(7, entrada, sizeof(entrada));
    TEST_ASSERT_NOT_NULL(strstr(danada.c_str(), "\"integra\":false"));

    uint8_t v1[44] = {0};
    v1[0] = (uint8_t)core::MotivoCuarentena::CrcInvalido;
    core::codificarRegistro(lectura(9), &v1[4]);
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(v1, sizeof(v1), e));
    TEST_ASSERT_EQUAL_UINT8(1, e.version);
    TEST_ASSERT_TRUE(e.detalle.empty());
    const std::string legada = core::exportarEntradaCuarentena(0, v1, sizeof(v1));
    TEST_ASSERT_NOT_NULL(strstr(legada.c_str(), "\"version\":1"));
    TEST_ASSERT_NOT_NULL(strstr(legada.c_str(), "\"seq_no\":9"));
    TEST_ASSERT_NOT_NULL(strstr(legada.c_str(), "\"motivo\":\"crc_invalido\""));
}

/// HU-07 esc. 1 (revisión adversarial del 29/11/2026): la cuarentena conserva
/// la hora con la que salió el payload rechazado. Para una lectura sin SNTP al
/// capturar, captured_at/time_quality solo vivían en /tt/sello.bin, que el
/// siguiente registro sobrescribe: sin guardarlos, el payload rechazado no se
/// podía reconstruir. La entrada sigue siendo v2 (byte 2 y bytes 88-91), así
/// que una imagen anterior la lee igual.
void test_cuarentena_conserva_el_sello_con_que_salio_el_rechazado(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    core::RegistroLectura sinHora = lectura(1);
    sinHora.capturadoEpoch = 0;
    sinHora.poner(core::BANDERA_TIEMPO_SNTP, false);
    TEST_ASSERT_TRUE(cola.guardar(sinHora) == ResultadoGuardado::Guardado);
    guardarN(cola, 2, 2);

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    tx.motivo = "dispositivo_no_autorizado";
    tx.haySello = true;
    tx.sello.epoch = 1790350200u;  // 2026-09-25T15:30:00Z
    tx.sello.calidad = core::CalidadTiempo::Retrofechado;
    core::drenar(cola, tx, 1);
    tx.haySello = false;  // p. ej. un Invalido, que nunca se publicó
    core::drenar(cola, tx, 1);
    TEST_ASSERT_EQUAL_UINT32(2, cola.entradasCuarentena());

    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(0, entrada));
    TEST_ASSERT_EQUAL_UINT8(2, entrada[1]);  // mismo formato v2
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.integra);
    TEST_ASSERT_TRUE(e.haySello);
    TEST_ASSERT_EQUAL_UINT32(1790350200u, e.sello.epoch);
    TEST_ASSERT_TRUE(e.sello.calidad == core::CalidadTiempo::Retrofechado);
    TEST_ASSERT_EQUAL_STRING("dispositivo_no_autorizado", e.detalle.c_str());
    const std::string linea = core::exportarEntradaCuarentena(0, entrada, sizeof(entrada));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"captured_at\":\"2026-09-25T15:30:00Z\""));
    TEST_ASSERT_NOT_NULL(strstr(linea.c_str(), "\"time_quality\":\"sntp_backfilled\""));

    TEST_ASSERT_TRUE(cola.leerEntradaCuarentena(1, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_FALSE(e.haySello);
    const std::string sinSello = core::exportarEntradaCuarentena(1, entrada, sizeof(entrada));
    TEST_ASSERT_NOT_NULL(strstr(sinSello.c_str(), "\"time_quality\":null"));

    // El sello recorta el detalle a 44 caracteres (sin sello siguen siendo 48).
    core::SelloTiempo s;
    s.epoch = 0;
    s.calidad = core::CalidadTiempo::SinSincronizar;
    core::codificarEntradaCuarentena(core::MotivoCuarentena::RechazadoBackend, &entrada[4], std::string(60, 'x'),
                                     entrada, &s);
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_TRUE(e.integra);
    TEST_ASSERT_EQUAL_UINT32(44, (uint32_t)e.detalle.size());
    TEST_ASSERT_TRUE(e.haySello && e.sello.calidad == core::CalidadTiempo::SinSincronizar);
    const std::string unsynced = core::exportarEntradaCuarentena(2, entrada, sizeof(entrada));
    TEST_ASSERT_NOT_NULL(strstr(unsynced.c_str(), "\"captured_at\":null"));
    TEST_ASSERT_NOT_NULL(strstr(unsynced.c_str(), "\"time_quality\":\"unsynced\""));
}

/// HU-07 esc. 1: el desborde de la cuarentena NO tiene un tope fijo de
/// entradas (antes 250 + 250 en toda la vida del nodo: pasado ese número todo
/// rechazado se borraba aunque LittleFS tuviera cientos de KB libres). Con
/// espacio físico sobrante no se descarta ningún rechazado.
void test_desborde_de_cuarentena_lo_limita_el_espacio_real_no_un_tope(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(100, 10);
    c.maxRegistrosCuarentena = 2;
    c.tamBloqueFs = 1;
    a.capacidad = 4 * 1024 * 1024;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 1000);

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    tx.motivo = "lectura_invalida";  // p. ej. backlog de más de 7 días
    const core::ResumenDrenaje r = core::drenar(cola, tx, 2000);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_INT(1000, r.rechazados);
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(1000, cola.entradasCuarentena());
    TEST_ASSERT_EQUAL_UINT32(998, cola.cuarentenaEnDesborde());
    TEST_ASSERT_EQUAL_UINT32(0, cola.cuarentenaDesbordada());
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
}

/// HU-07 esc. 1 / HU-06: el desborde usa solo el espacio que la cola no
/// necesita para su capacidad nominal. Aunque haya bytes libres, los que
/// ocuparán los segmentos que aún faltan quedan para lecturas nuevas: los
/// rechazados no le quitan capacidad al buffer. Los que no caben quedan
/// retenidos en su segmento (ADR-02) hasta que una lectura nueva necesita el
/// sitio; entonces se descartan con evidencia.
void test_desborde_de_cuarentena_no_le_quita_capacidad_a_la_cola(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.maxRegistrosCuarentena = 1;
    c.tamBloqueFs = 1;
    // Cola nominal (4000 B + sus metadatos) + 1 entrada nominal + 2 de desborde.
    a.capacidad = 10 * 10 * core::TAM_REGISTRO + core::BLOQUES_METADATOS_LITTLEFS + 3 * core::TAM_ENTRADA_CUARENTENA;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    guardarN(cola, 1, 10);

    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_UINT32(3, cola.entradasCuarentena());
    TEST_ASSERT_EQUAL_INT(0, r.descartadosSinEspacio);
    TEST_ASSERT_EQUAL_INT(7, r.retenidosSinEspacio);
    TEST_ASSERT_EQUAL_UINT32(7, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());

    // La cola conserva su capacidad nominal entera para lecturas nuevas: el
    // segmento retenido cede su sitio y sus 7 rechazados quedan contados.
    for (uint32_t s = 11; s <= 110; ++s) {
        TEST_ASSERT_TRUE(cola.guardar(lectura(s)) == ResultadoGuardado::Guardado);
    }
    TEST_ASSERT_EQUAL_UINT32(100, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.total);
    TEST_ASSERT_EQUAL_UINT32(7, p.guardado.cuarentenaDescartados);
    TEST_ASSERT_EQUAL_UINT32(0, cola.retenidosEnCola());
}

/// Lo mismo contando como LittleFS: bloques de 4 KB y pares de metadatos del
/// directorio de segmentos, que se sueltan al drenar y vuelven a hacer falta
/// cuando la cola se llena otra vez (revisión adversarial del 29/11/2026: el
/// desborde se comía esos bloques y la cola perdía ~1000 lecturas antes de
/// llegar a 30 000). Partición de desarrollo y configuración del firmware.
void test_desborde_no_se_come_los_metadatos_que_la_cola_necesita(void) {
    AlmacenMemoria a;
    a.tamBloque = 4096;
    a.archivosPorPar = 50;  // 300 segmentos → 6 pares, 12 bloques (< 16 presupuestados)
    a.capacidad = 0x170000;  // partitions.csv
    PerdidasMemoria p;
    const core::ConfigCola c;  // 100 × 300, reserva 16 KB, 250 nominales, bloque 4 KB
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    for (uint32_t s = 1; s <= 30000; ++s) {
        TEST_ASSERT_TRUE(cola.guardar(lectura(s)) == ResultadoGuardado::Guardado);
    }
    TransmisorGuion tx;
    tx.porDefecto = ResultadoEnvio::Rechazado;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 30000);
    TEST_ASSERT_FALSE(r.detenido);
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
    TEST_ASSERT_TRUE(cola.cuarentenaEnDesborde() > 0);  // el desborde sigue existiendo

    // Un corte largo después: la cola vuelve a su capacidad nominal sin pérdidas.
    for (uint32_t s = 30001; s <= 60000; ++s) {
        TEST_ASSERT_TRUE(cola.guardar(lectura(s)) == ResultadoGuardado::Guardado);
    }
    TEST_ASSERT_EQUAL_UINT32(30000, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.total);
}

/// Tablas de particiones, contando en bloques de 4 KB de LittleFS: la cola
/// nominal (con su reserva y metadatos), la cuarentena nominal v2 (250 × 96 B
/// = 6 bloques) y la v1 heredada de un firmware previo (250 × 44 B = 3
/// bloques, se conserva) caben en las dos tablas; lo que sobra es el espacio
/// del desborde. Es la misma función con la que el firmware avisa al arrancar.
void test_cuarentena_nominal_cabe_en_la_particion_en_bloques(void) {
    const core::ConfigCola config;
    TEST_ASSERT_EQUAL_UINT32(6u + 3u, (uint32_t)core::bloquesCuarentenaNominal(config));
    const size_t minimo = core::bytesMinimosParticionConCuarentena(config);
    TEST_ASSERT_EQUAL_UINT32(1310720u + 9u * 4096u, (uint32_t)minimo);
    TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)(minimo % 4096u));
    TEST_ASSERT_TRUE(0x170000u >= minimo);  // partitions.csv
    TEST_ASSERT_TRUE(0x160000u >= minimo);  // partitions_produccion.csv
    // Holgura para el desborde: 39 bloques (desarrollo) y 23 (producción).
    TEST_ASSERT_EQUAL_UINT32(39u, (uint32_t)((0x170000u - minimo) / 4096u));
    TEST_ASSERT_EQUAL_UINT32(23u, (uint32_t)((0x160000u - minimo) / 4096u));
}

/// Sin cursor fiable se reenvía todo: duplicar es inofensivo (idempotencia
/// HU-11 en el backend), perder no.
void test_cursor_perdido_reenvia_desde_el_inicio(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    {
        core::ColaLecturas cola(a, p, config(10, 10));
        cola.montar();
        guardarN(cola, 1, 4);
        TransmisorGuion tx;
        tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Confirmado, ResultadoEnvio::Fallo};
        core::drenar(cola, tx, 100);
    }
    a.meta.clear();
    core::ColaLecturas cola(a, p, config(10, 10));
    const core::InformeMontaje inf = cola.montar();
    TEST_ASSERT_TRUE(inf.cursorReconstruido);
    TEST_ASSERT_EQUAL_UINT32(4, inf.pendientes);
}

/// Corte entre borrar un segmento consumido y actualizar el cursor.
void test_corte_entre_borrado_y_cursor(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    {
        core::ColaLecturas cola(a, p, config(2, 10));
        cola.montar();
        guardarN(cola, 1, 4);
        TransmisorGuion tx;
        tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Fallo};
        core::drenar(cola, tx, 100);  // cursor = (seg 1, idx 1)
    }
    a.segmentos.erase(a.segmentos.begin());  // el segmento 1 alcanzó a borrarse
    core::ColaLecturas cola(a, p, config(2, 10));
    const core::InformeMontaje inf = cola.montar();
    TEST_ASSERT_EQUAL_UINT32(2, inf.pendientes);
    core::RegistroLectura r;
    uint8_t bruto[core::TAM_REGISTRO];
    TEST_ASSERT_TRUE(cola.leerCabeza(r, bruto) == EstadoCabeza::Ok);
    TEST_ASSERT_EQUAL_UINT32(3, r.seqNo);
}

void test_sin_margen_en_el_sistema_de_archivos_es_saturacion(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(10, 10);
    c.reservaBytesLibres = 16 * 1024;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    a.libres = 1000;
    TEST_ASSERT_TRUE(cola.guardar(lectura(1)) == ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(1, p.guardado.total);
}

/// Un episodio de saturación abierto al reiniciar se vuelve a reportar.
void test_perdidas_sobreviven_al_reinicio(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    {
        core::ColaLecturas cola(a, p, config(1, 1));
        cola.montar();
        guardarN(cola, 1, 1);
        cola.guardar(lectura(2));
        cola.guardar(lectura(3));
    }
    core::ColaLecturas cola(a, p, config(1, 1));
    cola.montar();
    core::EstadoPerdidas e;
    TEST_ASSERT_TRUE(cola.consumirAvisoPerdidas(e));
    TEST_ASSERT_EQUAL_UINT32(2, e.total);
    TEST_ASSERT_TRUE(e.episodioAbierto);
}

class CerrojoEspia : public core::Cerrojo {
public:
    int profundidad = 0;
    int tomas = 0;
    void tomar() override { profundidad++; tomas++; }
    void soltar() override { profundidad--; }
};

class TransmisorQueVigilaElCerrojo : public core::Transmisor {
public:
    CerrojoEspia* cerrojo = nullptr;
    bool sostenidoDuranteEnvio = false;
    ResultadoEnvio enviar(const core::RegistroLectura&) override {
        if (cerrojo->profundidad != 0) sostenidoDuranteEnvio = true;
        return ResultadoEnvio::Confirmado;
    }
};

/// El mutex del buffer jamás se mantiene mientras se espera el PUBACK y el
/// acuse lógico: la tarea de sensores nunca debe esperar a la red.
void test_el_cerrojo_no_se_sostiene_durante_el_envio(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 5);
    CerrojoEspia cerrojo;
    TransmisorQueVigilaElCerrojo tx;
    tx.cerrojo = &cerrojo;
    const core::ResumenDrenaje r = core::drenar(cola, tx, 100, &cerrojo);
    TEST_ASSERT_EQUAL_INT(5, r.confirmados);
    TEST_ASSERT_FALSE(tx.sostenidoDuranteEnvio);
    TEST_ASSERT_EQUAL_INT(0, cerrojo.profundidad);
    TEST_ASSERT_TRUE(cerrojo.tomas >= 10);
}

/// Tablas de particiones: LittleFS debe alojar las 30 000 lecturas nominales.
void test_particiones_alojan_la_capacidad_nominal(void) {
    const core::ConfigCola config;  // 300 segmentos × 100 registros, reserva 16 KB
    TEST_ASSERT_EQUAL_UINT32(1310720u, (uint32_t)core::bytesMinimosParticion(config));  // 1280 KB
    TEST_ASSERT_TRUE(0x170000u >= core::bytesMinimosParticion(config));  // partitions.csv
    TEST_ASSERT_TRUE(0x160000u >= core::bytesMinimosParticion(config));  // partitions_produccion.csv
}

/// ADR-18, `buffer descartar`: se borra por tandas lo que había al pedirlo; lo
/// que llega después, la cuarentena y el cursor tras reiniciar quedan bien.
void test_descartar_por_tandas_respeta_lo_guardado_despues(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 7);  // segmentos {1,2,3} {4,5,6} {7}
    TransmisorGuion tx;
    core::drenar(cola, tx, 2);  // 1 y 2 con acuse: quedan 5 pendientes
    TEST_ASSERT_EQUAL_UINT32(5, cola.pendientes());

    const uint32_t ultimo = cola.prepararDescarte();
    guardarN(cola, 8, 8);  // llega después: segmento nuevo, fuera del descarte

    bool quedan = false;
    uint32_t descartados = cola.descartarTanda(ultimo, 2, quedan);
    TEST_ASSERT_EQUAL_UINT32(4, descartados);  // 3 del primer segmento y 4, 5, 6
    TEST_ASSERT_TRUE(quedan);
    descartados += cola.descartarTanda(ultimo, 2, quedan);
    TEST_ASSERT_EQUAL_UINT32(5, descartados);
    TEST_ASSERT_FALSE(quedan);
    TEST_ASSERT_EQUAL_UINT32(1, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.cuarentena.size());

    core::ColaLecturas tras(a, p, config(3, 10));
    tras.montar();
    TEST_ASSERT_EQUAL_UINT32(1, tras.pendientes());
    core::RegistroLectura r;
    uint8_t bruto[core::TAM_REGISTRO];
    TEST_ASSERT_TRUE(tras.leerCabeza(r, bruto) == EstadoCabeza::Ok);
    TEST_ASSERT_EQUAL_UINT32(8, r.seqNo);
}

/// ADR-18 + ADR-02: `buffer descartar` borra pendientes, no rechazados. Un
/// retenido en el segmento de cabeza se conserva (como la cuarentena): el
/// segmento sale de la FIFO pero no se borra, y nada se pierde sin rastro.
void test_descartar_conserva_los_retenidos_del_segmento_de_cabeza(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    a.libres = 0;
    core::ColaLecturas cola(a, p, configSinEspacio(5, 10));
    cola.montar();
    guardarN(cola, 1, 8);  // segmentos {1-5} {6-8}
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Rechazado, ResultadoEnvio::Fallo};
    tx.motivo = "dispositivo_no_autorizado";
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(7, cola.pendientes());

    const uint32_t ultimo = cola.prepararDescarte();
    bool quedan = true;
    uint32_t descartados = 0;
    while (quedan) descartados += cola.descartarTanda(ultimo, 1, quedan);
    TEST_ASSERT_EQUAL_UINT32(7, descartados);  // solo los pendientes
    TEST_ASSERT_EQUAL_UINT32(0, cola.pendientes());
    TEST_ASSERT_EQUAL_UINT32(1, cola.retenidosEnCola());
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)a.segmentos.count(1));  // el retenido sigue en flash
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.segmentos.count(2));
    TEST_ASSERT_EQUAL_UINT32(0, p.guardado.cuarentenaDescartados);
    uint8_t entrada[core::TAM_ENTRADA_CUARENTENA];
    core::EntradaCuarentena e;
    TEST_ASSERT_TRUE(cola.leerRetenido(0, entrada));
    TEST_ASSERT_TRUE(core::decodificarEntradaCuarentena(entrada, sizeof(entrada), e));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)e.registro[8]);
    TEST_ASSERT_EQUAL_STRING("dispositivo_no_autorizado", e.detalle.c_str());

    // Tras reiniciar sigue retenido y fuera de la FIFO; con sitio pasa a la cuarentena.
    core::ColaLecturas tras(a, p, configSinEspacio(5, 10));
    tras.montar();
    TEST_ASSERT_EQUAL_UINT32(0, tras.pendientes());
    TEST_ASSERT_EQUAL_UINT32(1, tras.retenidosEnCola());
    a.libres = 1024 * 1024;
    TransmisorGuion ok;
    const core::ResumenDrenaje r = core::drenar(tras, ok, 100);
    TEST_ASSERT_EQUAL_INT(1, r.retenidosMigrados);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)ok.enviados.size());
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)a.segmentos.count(1));
}

/// HU-06 esc. 2: tras formatear, lo rescatado en crudo vuelve a la cola en
/// orden FIFO y se drena como cualquier pendiente.
void test_rescatados_vuelven_a_la_cola_en_orden(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    std::vector<core::RegistroLectura> rescatados = {lectura(10, 4), lectura(11, 4), lectura(1, 5),
                                                     lectura(2, 5)};
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)core::reponerRescatados(cola, rescatados));
    TEST_ASSERT_EQUAL_UINT32(4, cola.pendientes());
    TransmisorGuion tx;
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)tx.enviados.size());
    TEST_ASSERT_EQUAL_UINT32(10, tx.enviados[0]);
    TEST_ASSERT_EQUAL_UINT32(11, tx.enviados[1]);
    TEST_ASSERT_EQUAL_UINT32(1, tx.enviados[2]);
    TEST_ASSERT_EQUAL_UINT32(2, tx.enviados[3]);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)core::reponerRescatados(cola, {}));
}

void test_descartar_con_la_cola_vacia_no_hace_nada(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    const uint32_t ultimo = cola.prepararDescarte();
    TEST_ASSERT_EQUAL_UINT32(0, ultimo);
    bool quedan = true;
    TEST_ASSERT_EQUAL_UINT32(0, cola.descartarTanda(ultimo, 10, quedan));
    TEST_ASSERT_FALSE(quedan);
}

void test_guardar_lote_escribe_una_vez_por_segmento_y_equivale_a_guardar(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    std::vector<core::RegistroLectura> lote;
    for (uint32_t s = 1; s <= 25; ++s) lote.push_back(lectura(s));

    size_t guardados = 0;
    TEST_ASSERT_TRUE(cola.guardarLote(lote.data(), lote.size(), guardados) == ResultadoGuardado::Guardado);

    TEST_ASSERT_EQUAL_UINT32(25, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(25, cola.pendientes());
    // 25 registros en segmentos de 10: 3 segmentos. Un registro abre cada uno
    // por el camino individual y el resto va en una sola escritura: 6 anexos,
    // no 25.
    TEST_ASSERT_TRUE(a.anexos <= 6);
    TransmisorGuion tx;
    core::drenar(cola, tx, 100);
    TEST_ASSERT_EQUAL_UINT32(25, (uint32_t)tx.enviados.size());
    for (uint32_t i = 0; i < 25; ++i) TEST_ASSERT_EQUAL_UINT32(i + 1, tx.enviados[i]);
}

void test_guardar_lote_con_la_cola_llena_guarda_lo_que_cabe(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(5, 2));  // 10 posiciones
    cola.montar();
    std::vector<core::RegistroLectura> lote;
    for (uint32_t s = 1; s <= 14; ++s) lote.push_back(lectura(s));

    size_t guardados = 0;
    TEST_ASSERT_TRUE(cola.guardarLote(lote.data(), lote.size(), guardados) == ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(10, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(10, cola.pendientes());
}

/// HU-06 esc. 3 / H12 (SAT r1 del 17/11): el llenado de banco (`buffer
/// llenar`) contaba como pérdida el sintético que no cabía y, además, la
/// lectura real que reutilizaba su seq_no: 61 seq únicos con episodio=62.
/// Política fijada: con la cola llena se CONSERVA la cola y NO se almacena lo
/// nuevo; un sintético no es una lectura, así que no cuenta ni consume seq_no.
/// Solo las lecturas reales no almacenadas cuentan, una vez cada una.
void test_llenado_banco_no_cuenta_sinteticos_y_cada_perdida_real_una_vez(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(5, 2));  // 10 posiciones
    cola.montar();

    uint32_t seq = 0;
    std::vector<core::RegistroLectura> lote;
    for (uint32_t i = 1; i <= 14; ++i) lote.push_back(lectura(seq + i));
    size_t guardados = 0;
    TEST_ASSERT_TRUE(cola.guardarLote(lote.data(), lote.size(), guardados, core::ContarPerdidas::No) ==
                     ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(10, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(0, cola.perdidas().total);
    TEST_ASSERT_FALSE(cola.perdidas().episodioAbierto);
    seq = core::ultimoSeqBanco(seq, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(10, seq);

    // Capturas reales con la cola saturada: cada una cuenta una vez.
    TEST_ASSERT_TRUE(cola.guardar(lectura(++seq)) == ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_TRUE(cola.guardar(lectura(++seq)) == ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.total);
    TEST_ASSERT_EQUAL_UINT32(2, p.guardado.episodio);
    TEST_ASSERT_EQUAL_UINT32(11, p.guardado.desdeSeq);
    TEST_ASSERT_EQUAL_UINT32(12, p.guardado.hastaSeq);
    // Pérdidas = seq_no del periodo afectado (sin doble conteo).
    TEST_ASSERT_EQUAL_UINT32(p.guardado.hastaSeq - p.guardado.desdeSeq + 1, p.guardado.episodio);

    // La cola se conservó: la cabeza sigue siendo la más antigua.
    core::RegistroLectura cabeza;
    uint8_t bruto[core::TAM_REGISTRO];
    TEST_ASSERT_TRUE(cola.leerCabeza(cabeza, bruto) == EstadoCabeza::Ok);
    TEST_ASSERT_EQUAL_UINT32(1, cabeza.seqNo);
    TEST_ASSERT_EQUAL_UINT32(10, cola.pendientes());
}

/// SAT r1: la cola se saturó por bytes libres (29 989, no 30 000). El
/// sintético rechazado por la reserva tampoco cuenta.
void test_llenado_banco_saturado_por_bytes_no_cuenta_sinteticos(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ConfigCola c = config(5, 10);
    c.reservaBytesLibres = 1000;
    core::ColaLecturas cola(a, p, c);
    cola.montar();
    a.libres = 500;  // por debajo de la reserva
    std::vector<core::RegistroLectura> lote;
    for (uint32_t i = 1; i <= 3; ++i) lote.push_back(lectura(i));
    size_t guardados = 0;
    TEST_ASSERT_TRUE(cola.guardarLote(lote.data(), lote.size(), guardados, core::ContarPerdidas::No) ==
                     ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(0, cola.perdidas().total);
    TEST_ASSERT_EQUAL_INT(0, p.escrituras);

    // La lectura real con el siguiente seq_no sí cuenta, una vez.
    TEST_ASSERT_TRUE(cola.guardar(lectura(core::ultimoSeqBanco(0, 0) + 1)) ==
                     ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(1, cola.perdidas().total);
    TEST_ASSERT_EQUAL_UINT32(1, cola.perdidas().desdeSeq);
}

/// Por defecto `guardarLote` cuenta (lecturas reales): no cambia su contrato.
void test_guardar_lote_por_defecto_cuenta_la_perdida(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(5, 1));
    cola.montar();
    std::vector<core::RegistroLectura> lote;
    for (uint32_t s = 1; s <= 7; ++s) lote.push_back(lectura(s));
    size_t guardados = 0;
    cola.guardarLote(lote.data(), lote.size(), guardados);
    TEST_ASSERT_EQUAL_UINT32(5, (uint32_t)guardados);
    TEST_ASSERT_EQUAL_UINT32(1, cola.perdidas().total);  // se detiene en el primer fallo
    TEST_ASSERT_EQUAL_UINT32(6, cola.perdidas().desdeSeq);
}

// ── HU-48: extremos de los pendientes (para pendientes_desde/hasta) ──────

void test_extremos_de_los_pendientes_entre_segmentos(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    core::RegistroLectura primero, ultimo;
    bool hayP = true, hayU = true;
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_FALSE(hayP);  // cola vacía
    TEST_ASSERT_FALSE(hayU);

    guardarN(cola, 1, 7);
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_TRUE(hayP && hayU);
    TEST_ASSERT_EQUAL_UINT32(1, primero.seqNo);
    TEST_ASSERT_EQUAL_UINT32(7, ultimo.seqNo);
    TEST_ASSERT_EQUAL_UINT32(lectura(1).capturadoEpoch, primero.capturadoEpoch);

    // Tras acusar 4 (el primer segmento entero y uno del segundo) el más
    // antiguo es el 5; leer los extremos no consume nada.
    TransmisorGuion tx;
    tx.guion = {ResultadoEnvio::Confirmado, ResultadoEnvio::Confirmado, ResultadoEnvio::Confirmado,
                ResultadoEnvio::Confirmado, ResultadoEnvio::SinConexion};
    core::drenar(cola, tx, 100);
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_EQUAL_UINT32(5, primero.seqNo);
    TEST_ASSERT_EQUAL_UINT32(7, ultimo.seqNo);
    TEST_ASSERT_EQUAL_UINT32(3, cola.pendientes());

    // Tras reiniciar, los mismos extremos.
    core::ColaLecturas tras(a, p, config(3, 10));
    tras.montar();
    tras.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_EQUAL_UINT32(5, primero.seqNo);
    TEST_ASSERT_EQUAL_UINT32(7, ultimo.seqNo);
}

/// Con la cabeza abierta y ya acusada entera (sin normalizar), el siguiente
/// guardado va al mismo segmento: el más antiguo es ese, no uno ya acusado.
void test_extremos_con_la_cabeza_acusada_y_abierta(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(10, 10));
    cola.montar();
    guardarN(cola, 1, 3);
    TransmisorGuion tx;
    core::drenar(cola, tx, 100);
    core::RegistroLectura primero, ultimo;
    bool hayP = true, hayU = true;
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_FALSE(hayP);
    guardarN(cola, 4, 4);
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_TRUE(hayP && hayU);
    TEST_ASSERT_EQUAL_UINT32(4, primero.seqNo);
    TEST_ASSERT_EQUAL_UINT32(4, ultimo.seqNo);
}

void test_extremo_corrupto_se_informa_como_ausente(void) {
    AlmacenMemoria a;
    PerdidasMemoria p;
    core::ColaLecturas cola(a, p, config(3, 10));
    cola.montar();
    guardarN(cola, 1, 5);
    a.segmentos.begin()->second[5] ^= 0xFF;  // registro 1, dentro del CRC
    core::RegistroLectura primero, ultimo;
    bool hayP = true, hayU = false;
    cola.extremosPendientes(primero, hayP, ultimo, hayU);
    TEST_ASSERT_FALSE(hayP);
    TEST_ASSERT_TRUE(hayU);
    TEST_ASSERT_EQUAL_UINT32(5, ultimo.seqNo);
}

// HU-06 esc. 3 (revisión adversarial del 29/11/2026): si LittleFS no monta
// (BUFFER_FORMATEAR_SI_NO_MONTA=0, sin partición o formateo fallido) nunca se
// llama a montar(). El contador persistente tiene que cargarse igual: si no,
// la primera lectura perdida reescribe NVS con total=1 y borra el histórico y
// el episodio abierto, justo la evidencia que se quería conservar.
void test_sin_volumen_el_contador_de_perdidas_sigue_desde_nvs(void) {
    AlmacenMemoria a;
    a.libres = 0;  // volumen sin montar: AlmacenLittleFS::bytesLibres() da 0
    PerdidasMemoria p;
    p.hay = true;
    p.guardado.total = 500;
    p.guardado.episodioAbierto = true;
    p.guardado.episodio = 20;
    p.guardado.desdeBoot = 7;
    p.guardado.desdeSeq = 100;
    core::ConfigCola c = config(3, 10);
    c.reservaBytesLibres = 16 * 1024;  // la del firmware
    core::ColaLecturas cola(a, p, c);
    cola.cargarPerdidas();  // sin montar()
    TEST_ASSERT_TRUE(cola.guardar(lectura(1, 8)) == ResultadoGuardado::SaturadoNoAlmacenado);
    TEST_ASSERT_EQUAL_UINT32(501, p.guardado.total);
    TEST_ASSERT_EQUAL_UINT32(21, p.guardado.episodio);
    TEST_ASSERT_EQUAL_UINT32(7, p.guardado.desdeBoot);   // el episodio abierto sigue
    TEST_ASSERT_EQUAL_UINT32(100, p.guardado.desdeSeq);
    TEST_ASSERT_EQUAL_UINT32(8, p.guardado.hastaBoot);
    core::EstadoPerdidas aviso;
    TEST_ASSERT_TRUE(cola.consumirAvisoPerdidas(aviso));
    TEST_ASSERT_EQUAL_UINT32(501, aviso.total);
}

void run_tests_cola(void) {
    RUN_TEST(test_sin_volumen_el_contador_de_perdidas_sigue_desde_nvs);
    RUN_TEST(test_cuarentena_conserva_el_sello_con_que_salio_el_rechazado);
    RUN_TEST(test_guardar_lote_escribe_una_vez_por_segmento_y_equivale_a_guardar);
    RUN_TEST(test_guardar_lote_con_la_cola_llena_guarda_lo_que_cabe);
    RUN_TEST(test_llenado_banco_no_cuenta_sinteticos_y_cada_perdida_real_una_vez);
    RUN_TEST(test_llenado_banco_saturado_por_bytes_no_cuenta_sinteticos);
    RUN_TEST(test_guardar_lote_por_defecto_cuenta_la_perdida);
    RUN_TEST(test_lecturas_sin_hora_de_un_arranque_previo_salen_en_orden_y_sin_hora);
    RUN_TEST(test_rechazo_sin_espacio_se_retiene_en_su_segmento_y_la_fifo_sigue);
    RUN_TEST(test_retenidos_sobreviven_al_reinicio_y_no_se_reenvian);
    RUN_TEST(test_retenidos_pasan_a_cuarentena_cuando_hay_espacio);
    RUN_TEST(test_segmento_retenido_cede_su_sitio_solo_cuando_hace_falta);
    RUN_TEST(test_tope_de_segmentos_retenidos_vuelve_al_descarte_con_evidencia);
    RUN_TEST(test_desalojo_de_retenidos_guarda_el_rango_en_nvs);
    RUN_TEST(test_descarte_suelto_es_un_rango_de_uno);
    RUN_TEST(test_retenido_conserva_motivo_del_backend_y_hora_publicada);
    RUN_TEST(test_retenido_con_hora_de_captura_la_conserva);
    RUN_TEST(test_retenidos_con_diccionario_lleno_no_se_descartan);
    RUN_TEST(test_particiones_alojan_la_capacidad_nominal);
    RUN_TEST(test_el_cerrojo_no_se_sostiene_durante_el_envio);
    RUN_TEST(test_fifo_estricto_entre_segmentos);
    RUN_TEST(test_sin_acuse_logico_no_se_borra_nada);
    RUN_TEST(test_reanuda_desde_el_ultimo_confirmado);
    RUN_TEST(test_aviso_80_por_ciento_una_vez_y_se_rearma);
    RUN_TEST(test_saturacion_preserva_antiguas_y_cuenta_perdidas);
    RUN_TEST(test_reinicio_recupera_pendientes_y_cursor);
    RUN_TEST(test_corte_a_mitad_de_escritura);
    RUN_TEST(test_registro_corrupto_va_a_cuarentena_sin_bloquear);
    RUN_TEST(test_rechazado_por_backend_va_a_cuarentena);
    RUN_TEST(test_rechazo_con_cuarentena_llena_va_al_desborde_sin_bloquear);
    RUN_TEST(test_desborde_de_cuarentena_respeta_la_reserva_libre);
    RUN_TEST(test_corrupto_con_cuarentena_llena_va_al_desborde);
    RUN_TEST(test_cuarentena_guarda_el_motivo_del_backend);
    RUN_TEST(test_descartes_de_cuarentena_sobreviven_al_reinicio);
    RUN_TEST(test_exportar_entrada_de_cuarentena);
    RUN_TEST(test_escritura_parcial_en_cuarentena_no_desalinea_las_siguientes);
    RUN_TEST(test_desborde_de_cuarentena_lo_limita_el_espacio_real_no_un_tope);
    RUN_TEST(test_desborde_de_cuarentena_no_le_quita_capacidad_a_la_cola);
    RUN_TEST(test_desborde_no_se_come_los_metadatos_que_la_cola_necesita);
    RUN_TEST(test_cuarentena_nominal_cabe_en_la_particion_en_bloques);
    RUN_TEST(test_cursor_perdido_reenvia_desde_el_inicio);
    RUN_TEST(test_corte_entre_borrado_y_cursor);
    RUN_TEST(test_sin_margen_en_el_sistema_de_archivos_es_saturacion);
    RUN_TEST(test_perdidas_sobreviven_al_reinicio);
    RUN_TEST(test_descartar_por_tandas_respeta_lo_guardado_despues);
    RUN_TEST(test_descartar_conserva_los_retenidos_del_segmento_de_cabeza);
    RUN_TEST(test_rescatados_vuelven_a_la_cola_en_orden);
    RUN_TEST(test_descartar_con_la_cola_vacia_no_hace_nada);
    RUN_TEST(test_extremos_de_los_pendientes_entre_segmentos);
    RUN_TEST(test_extremos_con_la_cabeza_acusada_y_abierta);
    RUN_TEST(test_extremo_corrupto_se_informa_como_ausente);
}
