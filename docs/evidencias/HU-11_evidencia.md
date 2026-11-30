# Evidencia de QA y Validación — HU-11: Publicación de Telemetría (QoS 1) con Idempotencia (Firmware Edge)

## 1. Resumen de la Historia de Usuario
- **ID**: HU-11
- **Título**: Publicación de Telemetría (QoS 1) con Idempotencia
- **Capa**: Edge & Backend Ingestion

---

## 2. Checklist de Verificación y Resultados

| Tarea | Rol | Criterio Verificado | Estado | Evidencia |
|---|---|---|---|---|
| **Verificar espera de PUBACK** | `[FW]` | En transmisión QoS 1, el nodo espera el PUBACK del broker. El PUBACK no elimina la lectura del buffer (regla de oro: solo el acuse lógico del backend libera el registro). | **PASS** | `TransmisorMQTT.cpp` & `test_sin_acuse_logico_no_se_borra_nada` |
| **Probar reintento con misma identidad** | `[FW]` | Cada retransmisión conserva estrictamente `device_id`, `boot_id` y `seq_no` originales. | **PASS** | `test_fifo_estricto_entre_segmentos` |
| **Probar descarte de lectura duplicada** | `[BE]` | La recepción repetida responde `duplicate` sin duplicar en base de datos. | **PASS** | `backend/tests/test_hu11_idempotencia.py` |
| **Probar registro de conflicto de payload** | `[BE]` | Si llega la misma tupla con datos modificados, se registra en tabla `conflictos`. | **PASS** | `backend/tests/test_hu11_idempotencia.py` |
| **Verificar paso a buffer al agotar reintentos** | `[FW]` | Si se agotan los reintentos, el dato se preserva en buffer LittleFS sin pérdidas. | **PASS** | `test_saturacion_preserva_antiguas_y_cuenta_perdidas` (Unity C++) |

---

## 3. Escenario 4: paso a LittleFS al agotar los reintentos y veredicto de CON-02 (30/11/2026)

**Diseño.** El firmware no tiene un paso de «agotar reintentos y pasar a LittleFS»: **toda** captura se
guarda en LittleFS antes de publicarse (almacenar y luego reenviar, `taskCaptura` en `main.cpp`) y solo un
acuse lógico `committed`/`duplicate` la libera (`core::drenar`). Una desconexión, se declare o no, deja la
lectura en el buffer. Esto cumple el criterio de forma más fuerte. Pruebas nativas:
`test_sin_acuse_logico_no_se_borra_nada`, `test_reanuda_desde_el_ultimo_confirmado` y
`test_transmisor_sin_puback_es_fallo_y_se_registra` (el transmisor con un doble de MQTT).

**Veredicto de CON-02 (pérdida larga de conectividad), con la evidencia que existe.** No se ejecutó nada
nuevo: el veredicto se redacta contra el criterio de la matriz v5 a partir de los documentos citados.

| Parte del criterio (matriz v5, fila CON-02) | Evidencia | Resultado |
|---|---|---|
| 0 pérdidas, 0 duplicados y serie completa tras un corte de Wi-Fi de 10 min | S2 r1 a r5, corte de Wi-Fi de unos 10 min: 0 faltantes, 0 duplicadas y 0 fuera de orden en las 5 repeticiones («OE3.I1 - Anexo - Estado de los 37 casos de prueba (21-11-2026)», fila CON-02; Memoria, Tabla 61) | **Cumple** (5 repeticiones; la matriz v5 propone 3, sin confirmar: «3 de 10 min; 3 de 1 h; 1 de 6 h de fondo (propuesta)») |
| Corte de 6 h «de fondo» | S3 r1 del 17/11/2026: 2 223 lecturas guardadas, 2 209 diferidas, 0 faltantes, vaciado en 400 s (misma fila) | **Cumple con desvío:** el corte de 6 h se hizo deteniendo el broker, no el Wi-Fi |
| Corte de Wi-Fi de 1 h (3 repeticiones propuestas) | No hay corrida («el corte de 1 h no se ejecutó», misma fila) | **Sin ejecutar** |
| Incidente SIN_DATOS registrado | LAT-04 cubre los cortes de S2 y S3: detección real de 30,1 a 59,8 s desde el último reporte (Anexo de los 37 casos, fila LAT-04) | **Cumple** |
| Primer ACK de cualquier registro en ≤ 30 s tras volver la red; vaciado reportado aparte | El vaciado sí está reportado (400 s en S3). El tiempo hasta el primer ACK no figura en la evidencia citada | **No verificado** |

**Veredicto:** CON-02 queda **«ejecutado con desvío»**, como en el anexo. Para HU-11 esc. 4 la parte que
importa (ninguna lectura se pierde durante la desconexión y todas se reenvían en orden) está respaldada en
banco con hardware real, pero con un firmware anterior al de esta rama. Para cerrar CON-02 falta: el corte de
Wi-Fi de 1 h, un corte de Wi-Fi (no de broker) de 6 h y medir el primer ACK tras volver la red, con el binario
de la rama (TP2).

**Pendiente, no se cierra desde el repositorio:** conciliar las 79 pérdidas que reporta el nodo de campo
(`_verificacion_2026-11-29/produccion/OBSERVACION_PRODUCCION.md`, hallazgo P7) con el detalle de episodios del
panel de sincronización (HU-48). Hace falta el panel desplegado o el historial del nodo. Aquí no se intenta
explicar esa cifra.
