#ifndef BUFFER_LITTLEFS_H
#define BUFFER_LITTLEFS_H

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "../core/ColaLecturas.h"
#include "../core/MontajeBuffer.h"
#include "../core/PerdidasPersistentes.h"
#include "../core/SelloEnvio.h"

/**
 * Buffer offline sobre LittleFS (HU-06/HU-07).
 *
 * Esta clase aporta SOLO dos cosas: el acceso real a flash y la exclusión
 * mutua entre la tarea de captura (escribe cada intervalo) y la de red (lee,
 * confirma y libera). Toda la política —FIFO, 80 %, saturación sin
 * sobrescribir, cuarentena, recuperación tras corte— es `core::ColaLecturas`,
 * probada en el host.
 *
 * Contador de pérdidas en NVS, no en LittleFS: se escribe justamente cuando
 * LittleFS está lleno.
 */
class BufferLittleFS {
public:
    BufferLittleFS();

    /// Monta LittleFS (HU-06 esc. 2, core::montarSistemaArchivos): reintenta
    /// el montaje y, si de verdad no monta, deja la evidencia en NVS ANTES de
    /// formatear (BUFFER_FORMATEAR_SI_NO_MONTA, decisión pendiente). Nunca en
    /// silencio: `formateado` y `informeSistemaArchivos()` van al evento `arranque`.
    bool begin(bool& formateado, core::InformeMontaje& informe, uint32_t bootId);
    const core::InformeMontajeFS& informeSistemaArchivos() const { return _informeFS; }
    /// HU-06 esc. 2: registros rescatados en crudo que volvieron a la cola tras formatear.
    uint32_t rescatadosRepuestos() const { return _rescatadosRepuestos; }
    /// HU-06 esc. 2 (comando `volcado`): el último volcado acotado de la
    /// partición, guardado en NVS antes de formatear. false si no hay.
    static bool leerVolcadoMontaje(uint8_t datos[core::TAM_VOLCADO_MONTAJE]);

    core::ResultadoGuardado guardar(const core::RegistroLectura& registro);
    /// Varias lecturas con una escritura por segmento (ver ColaLecturas::guardarLote).
    core::ResultadoGuardado guardarLote(const core::RegistroLectura* registros, size_t n, size_t& guardados,
                                        core::ContarPerdidas contar = core::ContarPerdidas::Si);

    /// Drena con el mutex tomado SOLO alrededor de cada operación de cola.
    core::ResumenDrenaje drenar(core::Transmisor& transmisor, int maxPorCiclo);

    /// ADR-18 (`buffer descartar`): descarta los pendientes que había al
    /// llamarla, por tandas de segmentos con el mutex tomado solo en cada una
    /// (borrar 300 archivos de una vez pasaría el watchdog de 5 s y frenaría la
    /// captura). `entreTandas` se llama entre tandas (watchdog). Llamar desde
    /// la tarea de red, nunca durante `drenar()`. No toca la cuarentena ni los
    /// retenidos en su segmento (ADR-02).
    uint32_t descartarPendientes(void (*entreTandas)());

    uint32_t pendientes();
    /// HU-48: pendiente más antiguo y más nuevo (ver ColaLecturas::extremosPendientes).
    void extremosPendientes(core::RegistroLectura& primero, bool& hayPrimero, core::RegistroLectura& ultimo,
                            bool& hayUltimo);
    uint8_t ocupacionPct();
    uint32_t capacidad();
    uint32_t cuarentenados();
    /// HU-07 esc. 1: histórico persistente de los que no cupieron ni en el desborde.
    uint32_t cuarentenaDesbordada();
    uint32_t entradasCuarentena();
    uint32_t cuarentenaEnDesborde();
    /// ADR-02: registros retenidos en su segmento (sin sitio en la cuarentena).
    uint32_t retenidosEnCola();
    /// ADR-02: retenidos descartados (con evidencia en NVS) para dejar sitio a lecturas nuevas.
    uint32_t retenidosDesalojados();
    /// Entradas de la cuarentena v1 heredada (/tt/cuarentena.bin, solo lectura).
    uint32_t entradasCuarentenaV1();
    /// HU-07 esc. 1 (comando `cuarentena <desde> [n]`): una línea JSON por
    /// entrada, como mucho `n` desde el índice `desde` (primero las v2, detrás
    /// las v1 heredadas y al final los retenidos en su segmento, ADR-02).
    /// Devuelve cuántas se exportaron.
    uint32_t exportarCuarentena(uint32_t desde, uint32_t n, void (*linea)(const std::string&));
    uint32_t erroresEscritura();
    core::EstadoPerdidas perdidas();
    size_t bytesLibres();
    size_t bytesTotales();  ///< tamaño útil de LittleFS (B medido en el nodo)

    bool consumirAvisoOcupacion(uint8_t& pct);
    bool consumirAvisoPerdidas(core::EstadoPerdidas& estado);

    /// HU-11 esc. 2: persistencia del sello de hora del primer envío
    /// (/tt/sello.bin), con el mismo mutex que la cola.
    core::PersistenciaSello& persistenciaSello() { return _sello; }

private:
    class AlmacenLittleFS : public core::AlmacenSegmentos {
    public:
        std::vector<uint32_t> listarSegmentos() override;
        size_t tamanoSegmento(uint32_t id) override;
        size_t anexar(uint32_t id, const uint8_t* datos, size_t longitud) override;
        bool leer(uint32_t id, size_t desplazamiento, uint8_t* datos, size_t longitud) override;
        bool borrarSegmento(uint32_t id) override;
        bool leerMeta(const char* nombre, uint8_t* datos, size_t longitud) override;
        bool escribirMeta(const char* nombre, const uint8_t* datos, size_t longitud) override;
        size_t tamanoCuarentena() override;
        size_t anexarCuarentena(const uint8_t* datos, size_t longitud) override;
        bool leerCuarentena(size_t desplazamiento, uint8_t* datos, size_t longitud) override;
        size_t bytesLibres() override;
    };

    class LittleFSMontaje : public core::SistemaArchivos {
    public:
        bool hayParticion() override;
        bool montar() override;
        bool formatearYMontar() override;
        void esperar(uint32_t ms) override { delay(ms); }
        bool leerCrudo(size_t desplazamiento, uint8_t* datos, size_t longitud) override;
        size_t bytesParticion() override;
    };

    class EvidenciaMontajeNVS : public core::PersistenciaMontaje {
    public:
        bool cargar(core::EvidenciaMontaje& e) override;
        bool guardar(const core::EvidenciaMontaje& e) override;
        bool guardarVolcado(const uint8_t datos[core::TAM_VOLCADO_MONTAJE]) override;
    };

    class ClavesNVS : public core::AlmacenClaves {
    public:
        size_t leer(const char* clave, uint8_t* datos, size_t maximo) override;
        bool escribir(const char* clave, const uint8_t* datos, size_t longitud) override;
    };

    class CerrojoFreeRTOS : public core::Cerrojo {
    public:
        explicit CerrojoFreeRTOS(SemaphoreHandle_t m) : _m(m) {}
        void tomar() override { xSemaphoreTakeRecursive(_m, portMAX_DELAY); }
        void soltar() override { xSemaphoreGiveRecursive(_m); }

    private:
        SemaphoreHandle_t _m;
    };

    class SelloLittleFS : public core::PersistenciaSello {
    public:
        SelloLittleFS(SemaphoreHandle_t m, AlmacenLittleFS& almacen) : _m(m), _almacen(almacen) {}
        bool cargar(uint8_t datos[core::TAM_SELLO_ENVIO]) override;
        bool guardar(const uint8_t datos[core::TAM_SELLO_ENVIO]) override;

    private:
        SemaphoreHandle_t _m;
        AlmacenLittleFS& _almacen;
    };

    SemaphoreHandle_t _mutex;
    CerrojoFreeRTOS _cerrojo;
    AlmacenLittleFS _almacen;
    ClavesNVS _clavesNvs;
    core::PerdidasEnClaves _perdidas;  ///< "perdidas" PER1 + "cuar_desc" (rollback OTA)
    SelloLittleFS _sello;
    core::ColaLecturas _cola;
    core::InformeMontajeFS _informeFS;
    uint32_t _rescatadosRepuestos = 0;  ///< HU-06 esc. 2: rescatados en crudo que volvieron a la cola
};

#endif  // BUFFER_LITTLEFS_H
