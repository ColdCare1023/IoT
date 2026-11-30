#include "MontajeBuffer.h"

namespace core {

const char* nombreResultadoMontaje(ResultadoMontaje r) {
    switch (r) {
        case ResultadoMontaje::Montado:      return "montado";
        case ResultadoMontaje::Formateado:   return "formateado";
        case ResultadoMontaje::SinParticion: return "sin_particion";
        case ResultadoMontaje::Fallido:
        default:                             return "fallido";
    }
}

InformeMontajeFS montarSistemaArchivos(SistemaArchivos& fs, PersistenciaMontaje& persistencia, uint32_t bootId,
                                       const PoliticaMontaje& politica) {
    InformeMontajeFS inf;
    if (!persistencia.cargar(inf.evidencia)) inf.evidencia = EvidenciaMontaje();

    if (!fs.hayParticion()) {
        inf.resultado = ResultadoMontaje::SinParticion;
        return inf;
    }

    const uint32_t intentos = politica.intentos == 0 ? 1 : politica.intentos;
    for (uint32_t i = 0; i < intentos; ++i) {
        if (i > 0) fs.esperar(politica.esperaMs);
        if (fs.montar()) {
            inf.resultado = ResultadoMontaje::Montado;
            inf.intentosFallidos = i;
            if (i > 0) {
                inf.evidencia.montajesConReintento++;
                inf.evidencia.fallosUltimoEpisodio = i;
                inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
            }
            return inf;
        }
    }
    inf.intentosFallidos = intentos;
    inf.evidencia.fallosUltimoEpisodio = intentos;

    if (!politica.formatearSiNoMonta) {
        inf.evidencia.montajesFallidos++;
        inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
        inf.resultado = ResultadoMontaje::Fallido;
        return inf;
    }

    // La evidencia va ANTES de formatear: si el nodo se corta durante el
    // formateo, o el evento `arranque` nunca llega a publicarse, queda en NVS.
    inf.evidencia.formateos++;
    inf.evidencia.ultimoFormateoBoot = bootId;
    inf.evidenciaPersistida = persistencia.guardar(inf.evidencia);
    inf.resultado = fs.formatearYMontar() ? ResultadoMontaje::Formateado : ResultadoMontaje::Fallido;
    return inf;
}

}  // namespace core
