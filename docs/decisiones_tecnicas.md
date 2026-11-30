# Decisiones técnicas del firmware Edge (ADR resumidos)

Cada decisión indica el requisito que la motiva y lo que se sacrifica.

## ADR-01 · Buffer offline en registros binarios de 40 B, no en un JSON por archivo

- **Contexto.** HU-06 pide aguantar desconexiones prolongadas en la partición LittleFS (1,6 MB al decidirlo;
  1472 KB desde ADR-18).
  El firmware anterior guardaba un JSON (~500 B) por archivo con tope de 200 archivos (≈100 min a 30 s).
  En LittleFS cada archivo pequeño consume además metadatos propios.
- **Decisión.** Cada lectura se guarda como registro de 40 B con CRC32, en segmentos de 100 registros
  (4000 B ≈ 1 bloque). El JSON v1.0 se genera **al publicar**, de forma determinista desde el registro.
- **Consecuencias.** Capacidad configurada: 300 segmentos = **30 000 lecturas ≈ 83 h a 10 s** (intervalo vigente
  desde el 14/11/2026; ≈ 10,4 días con el intervalo anterior de 30 s; a validar en el piloto, HU-06 esc. 4). Un registro dañado se detecta con certeza (CRC32) y va a
  cuarentena. `boot_id`, `seq_no`, `captured_at` y valores no pueden alterarse entre captura y envío.
  Costo: un cambio de contrato JSON no reescribe lo ya almacenado (se serializa con el formato vigente;
  `firmware_version` sí es la de captura porque va dentro del registro).
- **Montaje de LittleFS (HU-06 esc. 2, 29/11/2026).** Antes, al primer fallo de montaje se formateaba
  la partición entera. Ahora `core::montarSistemaArchivos` reintenta (3 veces, 250 ms entre intentos),
  no formatea si monta en un reintento y, si de verdad no monta, escribe la evidencia en NVS
  (`fs_montaje`: formateos, `boot_id` del último, montajes con reintento, intentos fallidos) ANTES de
  formatear; el evento `arranque` la publica. Sin la partición etiquetada no se formatea nada. Límite:
  sin montar no hay forma de separar archivos corruptos de válidos; el descarte selectivo lo hace
  `ColaLecturas::montar` sobre un volumen que monta. Los reintentos cubren un fallo transitorio;
  ante un superbloque dañado (fallo determinista) rara vez ayudan, y con el valor por defecto se
  sigue formateando la partición entera. Desde el 30/11/2026 los registros válidos se **rescatan en
  crudo antes de formatear** (ver abajo); el criterio de HU-06 esc. 2 se cumple hasta el tope de RAM
  del rescate, no más allá.
  **Volcado previo (30/11/2026).** Antes de formatear (y también con `=0`), el firmware lee en crudo
  los primeros 256 B de los bloques 0 y 1 de la partición (el par de metadatos con el superbloque de
  LittleFS) con `esp_partition_read`, que en `produccion` descifra con la clave del chip, y los guarda
  en NVS (`fs_volcado`, 532 B con CRC32: `boot_id`, intentos fallidos, bytes leídos y datos). Si la
  partición ni se puede leer, el volcado queda igual con 0 bytes leídos. El evento `arranque` publica
  `fs_volcado_guardado` y `fs_volcado_bytes`, y el comando de consola `volcado` (consola
  desbloqueada) lo exporta en una línea JSON con los datos en hex y si aparece la marca `littlefs`.
  Así el formateo ya no borra la única evidencia de la causa. La lógica es `core::montarSistemaArchivos`
  (pruebas nativas `test_sin_montaje_vuelca_el_superbloque_antes_de_formatear`,
  `test_volcado_con_lectura_fallida_queda_registrado` y siguientes, con un doble de la partición).
  **Decisión provisional, pendiente de ratificar con el asesor:** se mantiene formatear tras los
  reintentos (`BUFFER_FORMATEAR_SI_NO_MONTA=1`: continuidad del monitoreo, con la evidencia y el volcado
  ya en NVS). Con `=0` el nodo opera sin buffer, cuenta cada lectura como perdida y deja la partición
  intacta para un análisis posterior desde el propio firmware.
  **Rescate en crudo antes de formatear (30/11/2026). Decisión provisional, pendiente de ratificar con
  el asesor.** Sin montar no hay archivos, pero cada registro (40 B) lleva su marca `TR`, su versión y
  su CRC32. Antes de formatear, `core::montarSistemaArchivos` recorre la partición entera en crudo
  (`esp_partition_read`, bloques de 4 KB con un solape de 39 B para el registro que cruza el borde, y a
  cualquier desplazamiento porque un archivo pequeño vive suelto dentro de los metadatos), conserva los
  `BUFFER_MAX_RESCATE_CRUDO` = 768 válidos **más recientes** (≈ 2 h a 10 s; 40 B c/u en RAM al arrancar,
  antes de WiFi y TLS), sin repetir `boot_id`/`seq_no` (LittleFS deja copias viejas al copiar en
  escritura) y en orden FIFO. Solo se descarta lo que falla el CRC. Tras formatear, `BufferLittleFS`
  los vuelve a guardar en la cola (`core::reponerRescatados`) y libera la RAM. El evento `arranque`
  publica `fs_rescatados`, `fs_rescatados_repuestos`, `fs_rescate_crc_invalido`,
  `fs_rescate_fuera_de_tope` y `fs_rescate_completo`. Consecuencias aceptadas: (1) el cursor se perdió
  con el volumen, así que también se reenvían registros que ya tenían acuse; el backend los devuelve
  como `duplicate` (HU-11) y se liberan; (2) un registro que estaba en cuarentena o retenido puede
  volver a la FIFO, y el backend lo rechaza otra vez (vuelve a la cuarentena); (3) con más de 768
  válidos, los más antiguos que no caben se pierden y quedan contados. `-DBUFFER_MAX_RESCATE_CRUDO=0`
  desactiva el rescate. Pruebas nativas:
  `test_sin_montaje_rescata_los_registros_validos_antes_de_formatear`,
  `test_rescate_en_crudo_acotado_conserva_los_mas_recientes`, `test_sin_formateo_no_se_rescata_en_crudo`
  y `test_rescatados_vuelven_a_la_cola_en_orden`. No probado en hardware: falta ENE-02 con 14 cortes en
  banco, incluidos cortes durante `guardar()`, y un superbloque dañado a propósito (TP2).

## ADR-02 · Liberar solo con acuse lógico; cuarentena en vez de borrar

- **Contexto.** Regla de oro: el `PUBACK` solo confirma recepción en el broker, no el `COMMIT`.
- **Decisión.** Un registro solo se libera con `committed`/`duplicate` del backend para el mismo
  `(boot_id, seq_no)`. `rejected`, CRC inválido o payload inválido → copia íntegra a
  `/tt/cuarentena2.bin` con su motivo, y el FIFO continúa.
- **Consecuencias.** Un registro malo no bloquea para siempre la cola, y nada desaparece sin copia.
- **Revisión (HU-07 esc. 1, 29/11/2026).** Antes, con la cuarentena llena (250), un `rejected` detenía
  el drenaje (la FIFO quedaba bloqueada) y un corrupto o inválido se descartaba contándolo solo en RAM.
  Ahora la FIFO nunca se detiene por la cuarentena: llena la nominal (250, presupuestada en la
  partición junto con la v1 heredada: 9 bloques, `bytesMinimosParticionConCuarentena`), la entrada va
  al desborde, **sin tope de entradas**: se admite mientras los bytes libres reales de LittleFS
  superen la reserva de 16 KB más los bloques que la cola necesita todavía para su capacidad nominal
  (`ColaLecturas::bytesComprometidosCola`: los de datos y la parte de los 16 bloques de metadatos de
  directorio proporcional a los segmentos que faltan, porque LittleFS suelta esos pares al drenar y
  los vuelve a pedir al llenarse) más un bloque. Solo sin ese espacio físico se descarta, con
  evidencia persistente en NVS (clave propia `cuar_desc`, con CRC: total, `boot_id`, `seq_no` y motivo del
  último) y el evento `registros_en_cuarentena` (`descartados_sin_espacio`, `ultimo_descartado_*`).
  Desde el 30/11/2026 también queda el **rango del último lote descartado** (HU-06 esc. 3, opcional de la
  matriz) en otra clave, `cuar_rango` (20 B, CRC: `boot_id`/`seq_no` del primero y cuántos): un descarte
  suelto es un lote de uno y un segmento retenido que cede su sitio, varios. Va en el evento
  (`ultimo_lote_desde_boot_id`, `ultimo_lote_desde_seq_no`, `ultimo_lote_registros`) y en el resumen del
  comando `cuarentena`. `cuar_desc` conserva sus 24 B para que una imagen previa la siga leyendo
  (`test_rango_de_descartes_en_clave_propia`, `test_desalojo_de_retenidos_guarda_el_rango_en_nvs`,
  `test_descarte_suelto_es_un_rango_de_uno`).
  La clave `perdidas` sigue siendo PER1 de 44 B, sin cambios: el firmware admite rollback OTA y la
  imagen previa la lee con un búfer de 44 B (`core::PerdidasEnClaves`).
  Cada entrada (v2, 96 B con CRC32) guarda el registro tal cual, el motivo y el detalle del backend (el
  `estado` del acuse: `payload_rechazado`, `lectura_invalida`...) o del validador local. Un rechazo del
  backend guarda además el sello con que salió el payload (época de `captured_at` y `time_quality`, byte 2
  y bytes 88-91; el detalle se recorta a 44 B): para una lectura sin SNTP al capturar esa hora solo
  estaba en `/tt/sello.bin`, que el registro siguiente sobrescribe. Con el registro, el sello y el
  `device_id` se vuelve a serializar el JSON rechazado y su `content_sha256`. La exportación lo da como
  `captured_at`/`time_quality` (null si la entrada no lo tiene). El comando de
  consola `cuarentena` da los contadores (también con la consola bloqueada, como `estado`) y
  `cuarentena <desde> [n]` exporta una página de como mucho 50 entradas, una línea JSON por entrada,
  incluida la v1 (`/tt/cuarentena.bin`, 44 B) de un firmware previo, que no se toca. Exportar
  registros exige la consola desbloqueada (IOT-002): son lecturas de la cadena de frío. Las páginas
  acotan el tiempo sin atender MQTT (≈ 1 s a 115 200 baudios por página).
  **Límite físico, con números.** Por encima de lo nominal el presupuesto deja 39 bloques (desarrollo,
  1472 KB) o 23 (producción, 1408 KB), ≈ 1600 o ≈ 900 entradas de desborde. Con la cola vacía el
  desborde no usa los 16 bloques de metadatos presupuestados (prueba nativa con un almacén por bloques
  de 4 KB y pares de directorio: tras rechazar 30 000 lecturas, la cola vuelve a guardar 30 000 sin
  pérdidas). Una entrada (96 B) ocupa más
  que el registro (40 B), y el espacio que libera un segmento drenado vuelve a quedar comprometido para
  la cola. Por eso un rechazo del backlog entero (p. ej. todo más antiguo que 7 días,
  `lectura_invalida`; o un equipo no registrado, `dispositivo_no_autorizado`) con 30 000 lecturas
  conserva del orden de 1 000–2 500 en cuarentena y descarta el resto con evidencia contable: no caben
  físicamente sin quitarle capacidad al buffer de lecturas nuevas.
  **Decisión provisional, pendiente de ratificar con el asesor (30/11/2026): retener en su segmento.**
  Sin sitio en la cuarentena ni en su desborde, el registro ya no se descarta: se **retiene en su propio
  segmento** (40 B, sin copiarlo). `/tt/retenidos.bin` (tamaño fijo ≈ 2,7 KB, CRC32, formato `RTN2`)
  anota segmento, posición, motivo (`crc_invalido`, `payload_invalido`, `rechazado_backend`), **el motivo
  del backend y la hora con la que salió el payload** **antes** de mover el cursor, así un corte no puede
  borrar el segmento al arrancar. El motivo del backend y la hora van en un diccionario de
  `MAX_DESCRIPTORES_RETENIDOS` = 9 combinaciones distintas que se reutilizan al liberarse (un rechazo
  masivo repite el mismo motivo; la hora retrofechada se guarda como desplazamiento época − uptime, que es
  constante dentro de un arranque). Si las 9 están ocupadas, el registro **igual se retiene** con su
  motivo y el detalle sale como `retenido_sin_detalle` (no se descarta). El cursor avanza (la FIFO no se detiene), el registro no
  se reenvía y el segmento consumido sale de la FIFO, pero no se borra. El criterio de HU-07 esc. 1 («sin
  bloquear la FIFO y sin borrarlo») se cumple mientras haya segmentos retenidos disponibles. Reglas:
  - **La cadena de frío sigue teniendo prioridad.** Un segmento retenido no le quita capacidad a la cola:
    si una lectura nueva necesita su sitio (posición de segmento o bloques libres), se borra el retenido
    más antiguo y sus registros se cuentan como descartados en NVS (`cuar_desc`, con la identidad del
    último, y `cuar_rango`, con el primero y cuántos), igual que antes. La prueba con un almacén por bloques de 4 KB lo confirma: tras rechazar
    30 000 lecturas, la cola vuelve a guardar 30 000 sin pérdidas.
  - **Vuelta a la cuarentena.** En cada ciclo de drenaje, si vuelve a haber sitio, los retenidos pasan a
    la cuarentena con su motivo del backend y su hora, como cualquier rechazo, y el segmento se libera (`ColaLecturas::migrarRetenidos`).
  - **Tope.** Como mucho `BUFFER_MAX_SEGMENTOS_RETENIDOS` = 30 segmentos (3 000 lecturas). Pasado el tope,
    vuelve el descarte con evidencia.
  - **Exportación y eventos.** `cuarentena <desde> [n]` exporta los retenidos al final del índice, como
    entradas v2 con el motivo del backend como `detalle` y `captured_at`/`time_quality` con que salieron. El evento `registros_en_cuarentena` añade
    `retenidos_sin_espacio`, `retenidos_en_cola`, `retenidos_migrados` y `retenidos_desalojados`.
  - **Reversible.** Con `-DBUFFER_RETENER_SIN_ESPACIO=0` (`ConfigCola::retenerSinEspacio = false`) vuelve la
    política previa: descartar con evidencia. Las pruebas de esa alternativa siguen en la suite.
  - **Pruebas nativas.** `test_rechazo_sin_espacio_se_retiene_en_su_segmento_y_la_fifo_sigue`,
    `test_retenidos_sobreviven_al_reinicio_y_no_se_reenvian`,
    `test_retenidos_pasan_a_cuarentena_cuando_hay_espacio`,
    `test_segmento_retenido_cede_su_sitio_solo_cuando_hace_falta`,
    `test_tope_de_segmentos_retenidos_vuelve_al_descarte_con_evidencia`,
    `test_retenido_conserva_motivo_del_backend_y_hora_publicada`,
    `test_retenido_con_hora_de_captura_la_conserva`,
    `test_retenidos_con_diccionario_lleno_no_se_descartan` y
    `test_desborde_no_se_come_los_metadatos_que_la_cola_necesita`.
  - **Falta en hardware:** BUF-08/INT-09 contra EMQX Cloud y FastAPI (rechazo forzado, cuarentena, FIFO que
    continúa y `LECTURA_RECHAZADA_*` en `audit_logs`).
  Sigue abierta la otra mitad de la decisión: distinguir un rechazo sistemático (equipo dado de baja con
  `rejected` en vez de `revoked`) para retener el backlog sin enviarlo.
  Desde la revisión adversarial del 29/11/2026 un `rejected` solo manda a cuarentena si trae la huella
  de lo que el nodo publicó (IOT-008, `core::resultadoDeAck`); uno ajeno o falsificado se reintenta y
  no puede vaciar la FIFO hacia el descarte. Un rechazo legítimo y sistemático del backend sí puede.

## ADR-03 · Saturación: preservar lo antiguo, contar lo nuevo

- **Contexto.** Doc. de responsabilidades: "preserva los registros antiguos sin sobrescribirlos
  silenciosamente e incrementa un contador persistente". El firmware anterior hacía lo contrario
  (borraba el más antiguo).
- **Decisión.** Al 100 % la lectura nueva no se guarda; se incrementa `perdidas_total` en **NVS**
  (no en LittleFS, que está lleno) con el periodo `(boot_id, seq_no, época)` inicial y final del
  episodio. Aviso único al cruzar el 80 % (rearme bajo 70 %).
- **Consecuencias.** La brecha es visible por tres vías: evento `buffer_saturado`, salto de `seq_no`
  y contador en `estado_nodo` (HU-48 esc. 2).
- **Redacción de la política (HU-06 esc. 3).** «Al llegar al umbral de capacidad se **conserva la cola**
  y la lectura nueva **no se almacena**; se cuenta como pérdida con su periodo afectado». El criterio del
  plan que dice «descarta el más antiguo» describe el firmware anterior, no este (ver la observación de
  SAT r1, H12). *Decisión provisional, pendiente de ratificar con el asesor*: la fija la prueba nativa
  `test_saturacion_preserva_antiguas_y_cuenta_perdidas` y, para el modo banco,
  `test_llenado_banco_no_cuenta_sinteticos_y_cada_perdida_real_una_vez`.
- **Revisión (H12, 30/11/2026): doble conteo del modo banco.** En SAT r1 (v1.2.0) el sintético que no
  cabía (seq 29998) se contó como pérdida y la lectura real que reutilizó su `seq_no` también: 61 `seq_no`
  únicos con `episodio=62`. Un intento anterior consumía ese `seq_no` para no reutilizarlo, pero seguía
  contando un sintético como lectura perdida. Ahora `buffer llenar` escribe con
  `ContarPerdidas::No`: un sintético que no cabe no cuenta en `perdidas_total`, no abre episodio ni
  consume `seq_no` (`core::ultimoSeqBanco`). El contador cuenta solo lecturas reales no almacenadas, una
  vez cada una, y coincide con los huecos de `seq_no` en la base. Las lecturas reales siguen usando
  `ContarPerdidas::Si` (valor por defecto). Falta repetir SAT con este firmware (TP2).

## ADR-04 · Sin hora inventada

- **Contexto.** El firmware anterior, sin NTP, usaba la hora de compilación: fechas plausibles pero falsas.
- **Decisión.** `captured_at = null` + `time_quality = "unsynced"` si no hay SNTP. Si SNTP llega más tarde
  en el mismo arranque, se retrofecha con el uptime monótono (`sntp_backfilled`). `uptime_s` viaja siempre.
- **Lecturas sin hora entre arranques (HU-07 esc. 3, 30/11/2026).** Qué pasa con las lecturas de un
  arranque que **nunca** tuvo SNTP (p. ej. el nodo arranca sin Internet, guarda en LittleFS y se reinicia
  antes de sincronizar):
  1. **En el nodo.** El registro guarda `boot_id`, `seq_no` y `uptime_s` del arranque en que se capturó,
     y `captured_at` vacío. La base época↔uptime solo vale para su propio arranque
     (`core::BaseTiempo::bootId`): una lectura de un arranque anterior no se retrofecha con la hora del
     arranque actual, porque el uptime se reinició y la fecha sería falsa. Sale `unsynced` con
     `captured_at = null`. Por HU-11 esc. 2, la hora se sella en el primer envío (`/tt/sello.bin`): una
     lectura que salió `unsynced` no cambia de hora en los reintentos.
  2. **Orden.** El drenaje es FIFO estricto en el orden de captura (segmentos por id, registros por
     posición), así que la cola conserva el orden entre arranques aunque no haya hora. Dentro de un
     arranque, `uptime_s` da la separación relativa entre lecturas. Entre arranques sin hora solo se
     sabe el orden (`boot_id` creciente y FIFO), no el tiempo transcurrido.
  3. **En el backend.** `received_at` es la hora de llegada, nunca la de captura. Si el mismo arranque
     llega a tener una lectura sincronizada, `reanclar_no_sincronizadas` reconstruye
     `timestamp_estimado = (timestamp − uptime_ms) del ancla + uptime_ms` de cada `unsynced` del arranque.
     `timestamp` no se toca y el resultado se marca como `origen_hora = "reconstruida"`. Si el arranque
     nunca sincronizó, no hay ancla: la lectura se conserva con `sin_hora = true` y
     `origen_hora = "recepcion"`, para que la interfaz la rotule «sin hora» y no la ubique en la curva. No se
     inventa una hora.
  4. **Consecuencia para el reporte.** Esas lecturas cuentan para la integridad (no hay hueco de
     `seq_no`) y su valor se conserva, pero no pueden situarse en el tiempo ni evaluarse contra una
     ventana horaria. Un reporte debe presentarlas aparte, como «lecturas sin hora» con su `boot_id` y
     su rango de `seq_no`, y no interpolarlas.
  Cubierto por pruebas: `test_sin_sntp_captured_at_es_null` y `test_retrofechado_en_el_mismo_arranque`
  (firmware), y las del backend citadas en la matriz (reanclaje y «sin NTP»). En este repositorio no
  hay una medición de campo de cuántas lecturas quedan sin hora; el vaciado de varios días con el
  firmware corregido queda pendiente (TP2).

## ADR-05 · Drivers propios para DS18B20 y SHT31

- **Contexto.** El requisito pide CRC explícito, timeout y motivo de falla. DallasTemperature devuelve
  −127 °C para todo error; Adafruit_SHT31 devuelve NaN sin distinguir CRC de ausencia.
- **Decisión.** OneWire directo (scratchpad + CRC-8 Maxim) y Wire directo (trama de 6 B + CRC-8 Sensirion).
  La decodificación está en `core/Sensores.cpp`, probada con los vectores de las hojas de datos.
- **Detalle notable.** Un scratchpad de nueve ceros tiene CRC 0 y "pasaría" el checksum como 0,0 °C:
  se rechaza antes. El valor 85,0 °C de *power-on reset* se marca `power_on_reset`.

## ADR-06 · MQTT 3.1.1 (desviación documentada respecto a "MQTT 5.0")

- **Contexto.** El documento pide MQTT 5.0. El core Arduino fijado no incluye cliente MQTT 5 compilado
  (esp-mqtt sin `CONFIG_MQTT_PROTOCOL_5`), y la librería con PUBACK verificable (`256dpi/MQTT`, lwmqtt)
  es 3.1.1.
- **Decisión.** Mantener 3.1.1 sobre TLS 8883. EMQX Serverless acepta ambos.
- **Qué se cumple igual.** TLS con validación de CA y hostname, sin fallback; QoS 1 con PUBACK; LWT;
  usuario = `device_id` + token; ACL por tópico en el broker; acuse lógico de aplicación.
- **Qué cambia.** El rechazo de credenciales llega como código 3.1.1 `0x05 Not authorized` en vez de
  `0x87` (HU-10/HU-44 lo piden "cuando aplique"). Sin *reason strings* ni *user properties*.
- **Salida futura.** Con el core ya en 3.x (ADR-11), pasar a `esp-mqtt` con `CONFIG_MQTT_PROTOCOL_5`
  exige compilar el framework con `custom_sdkconfig` y revalidar el contrato de acuses en hardware.

## ADR-07 · Sin respaldo de energía (fuera de alcance)

- **Contexto.** El nodo se alimenta de la red eléctrica y no incluye batería ni UPS.
- **Decisión.** Ante un corte el nodo deja de medir. Lo ya capturado permanece en el buffer FIFO de
  LittleFS y se reenvía al volver la energía, con un `boot_id` nuevo; el backend reporta el hueco como
  incidente `NO_DATA`. No hay lectura analógica de batería ni sensado de suministro; `power_source` queda
  reservado (siempre `null`) en el contrato v1.0.

## ADR-08 · Excursiones simuladas solo en un firmware aparte

- **Contexto.** La demo necesita provocar una excursión sin arriesgar medicamentos.
- **Decisión.** Entorno `demo` (`MODO_DEMO=1`, `device_id = ESP32_DEMO_01`): botón BOOT 1 s o comando
  `demo excursion 12.5 4`. Cada lectura afectada lleva `"simulated": true`. El código no existe en el
  binario de producción (`#if MODO_DEMO`). Alternativa sin hardware: `simulacion_excursiones/` en el repositorio ColdCare1023/Backend.
- **IOT-005.** El firmware demo nunca hereda el `device_id` de NVS (usa siempre `ESP32_DEMO_01`). Si NVS
  guarda un `device_id` distinto —el firmware demo se instaló sobre un nodo productivo aprovisionado—, la
  identidad queda bloqueada: el nodo captura en LittleFS pero no entrega token al cliente MQTT ni
  publica (`core::resolverIdentidad`, pruebas nativas). El backend además rechaza `simulated:true` de
  dispositivos no marcados como demo (BE-015).

## ADR-09 · Dos tareas en el núcleo 1, captura con más prioridad

- Captura (prioridad 3) y red (2) en el núcleo 1; la pila Wi-Fi queda en el 0. La captura preempta el
  handshake TLS y **nunca** espera a la red: el mutex del buffer solo se toma por operación de cola y se
  suelta durante el PUBACK + acuse (verificado por `test_el_cerrojo_no_se_sostiene_durante_el_envio`).
- Watchdog = peor `connect()` (DNS 21 s + TCP 10 s + TLS 10 s + una lectura de 10 s + CONNACK 5 s =
  56 s) + 4 s = 60 s ≤ keep-alive 60 s (`static_assert`; cálculo y fuentes en `core/PlazosConexion.h`,
  ver ADR-19). Antes era 2 × (TLS 10 s + CONNACK 5 s) = 30 s y no cubría DNS ni TCP (H1 del banco).
- Los 10 s de TCP y de cada lectura del socket solo valen si se aplican con
  `setConnectionTimeout()`: `NetworkClient` tiene su propio `_timeout` (30 s por defecto), distinto
  del de `Stream` que fija `setTimeout()`. El 21/11/2026, con un `mqtt_host` inalcanzable (la laptop
  cambió de IP), el nodo se reiniciaba en bucle (`reset=TASK_WDT` cada ~40 s, consola casi muda);
  con `setConnectionTimeout()` pasó 598 s sin reinicios (v1.2.1). Desde v1.2.3 se fijan los dos.

## ADR-10 · El puerto y el esquema MQTT no son configurables (HU-14)

- `MQTT_PORT` fijo en 8883: definirlo por build flag es un `#error`, y un `static_assert` en el cliente
  impide otro valor. `mqtt_host` solo acepta un nombre de host (sin `mqtt://`, sin `:1883`, sin ruta).
  Una configuración errónea deja al nodo sin conectar (y guardando en LittleFS), nunca en texto plano.

## ADR-11 · Migración a Arduino-ESP32 3.x / ESP-IDF 5.5 (IOT-003)

- **Contexto.** El firmware se fijó en Arduino core 2.0.17 (ESP-IDF 4.4) por estabilidad. Espressif
  declaró el fin de vida de la rama 4.4 en julio de 2024 (AR2024-008): la pila Wi-Fi, mbedTLS, LwIP y
  el bootloader del nodo dejaron de recibir parches de seguridad.
- **Decisión.** Plataforma pioarduino `55.03.312-1` (Arduino-ESP32 3.3.12, ESP-IDF 5.5.5), fijada por
  versión exacta. La plataforma oficial de PlatformIO no publica Arduino 3.x.
- **Cambios de código.** Solo el watchdog: en IDF 5 el core ya inicializa el TWDT, así que
  `inicializarWatchdog()` lo reconfigura (`esp_task_wdt_reconfigure`) con el mismo plazo, panic y
  vigilancia del idle de la CPU0 que tenía en 4.4. `WiFiClientSecure`, LittleFS, SNTP y la librería
  MQTT compilan sin cambios.
- **Verificado.** Compilación de `esp32dev` y `demo` sin avisos y las 77 pruebas nativas.
- **Pendiente en hardware.** Ensayo de duración en el banco (watchdog, reconexión TLS contra EMQX,
  buffer LittleFS existente, consumo de RAM en el handshake). El ocupado de flash sube a ~89 % de la
  partición de aplicación (1216 KB entonces; 1280 KB desde ADR-18).

## ADR-12 · Hora SNTP no autenticada (IOT-007)

- **Contexto.** SNTP no está autenticado: un intermediario en la red del local puede responder otra hora y
  desplazar `captured_at` de lecturas marcadas `sntp_synced`, dentro de la ventana que acepta el backend.
- **Decisión en el nodo.** Dentro de un arranque, la relación época↔uptime solo cambia por la deriva del
  oscilador (milisegundos por hora). Una sincronización posterior que la mueva más de 120 s, o una época
  fuera de 2024–2100, se descarta y se conserva la base vigente (`core::evaluarSincronizacion`, pruebas
  nativas). Los rechazos se cuentan en `estado_nodo.saltos_reloj_rechazados` y se registran en el log.
- **Límite.** La primera sincronización de cada arranque no tiene referencia en el nodo; la contrasta el
  backend con `received_at` y con la base de las lecturas previas del mismo arranque.
- **TLS.** El core compila mbedTLS sin `CONFIG_MBEDTLS_HAVE_TIME_DATE`: el handshake valida la CA y el
  nombre del servidor, no las fechas. HU-09 esc. 2 exige rechazar el certificado expirado, así que el nodo
  lo comprueba aparte (`core::evaluarVigencia`, pruebas nativas): tras el handshake y ANTES del CONNECT
  (que lleva el token) revisa `notBefore`/`notAfter` de toda la cadena enviada por el broker con la hora
  SNTP. Vencido, aún no válido o fecha corrupta → se cierra el socket sin enviar credenciales y cuenta
  como intento fallido (backoff).
- **Sin hora SNTP (corregido el 29/11/2026).** Antes, sin hora la sesión se abría con CA y nombre validados
  y la vigencia se revisaba al llegar SNTP: con un certificado vencido el token ya había salido, lo que
  incumple «la conexión se rechaza». Ahora solo una cadena `Vigente` autoriza el CONNECT
  (`core::decidirEnvioCredenciales`). Sin hora el nodo no intenta ni el TLS (`horaPermiteEvaluarVigencia`),
  no cuenta un fallo del broker y vuelve a mirar en cada vuelta de la tarea de red (que alimenta el
  watchdog); la tarea de captura no depende de la red y las lecturas se acumulan en LittleFS. SNTP reintenta
  por su cuenta (lwIP).
- **Tope de la espera (`TLS_ESPERA_HORA_TOPE_MS`, 5 min por defecto, `build_flags`).** Al cruzarlo, y luego
  cada tope, el nodo lo registra en el log y fuerza otra consulta SNTP (`esp_sntp_restart`,
  `core::EsperaHoraCertificado`). Tras el tope el nodo **sigue sin conectar**: no hay excepción, porque
  conectar sin poder comprobar la vigencia es justo lo que prohíbe el criterio. El costo es que un local sin
  acceso a NTP no transmite: las lecturas esperan en LittleFS (~83 h a 10 s) y el backend ve el LWT o la
  ausencia de datos. La consola `estado` muestra `espera_hora_connect`.
- **Mínimo del tope: 60 s (`core::ESPERA_HORA_TOPE_MINIMO_MS`).** Cada aviso llama a `esp_sntp_restart`, que
  cancela la consulta en curso; una consulta tarda hasta 41 s en el peor caso (retardo de arranque aleatorio
  de 5 s + DNS 21 s + 15 s de espera de respuesta). Con un tope de 0 o de pocos segundos la tarea de red
  (una vuelta cada ~500 ms) reiniciaba SNTP antes de que respondiera y el nodo no volvía a conectar. Un
  `TLS_ESPERA_HORA_TOPE_MS` menor no compila (`static_assert`) y la clase eleva al mínimo cualquier valor
  inferior.
- **Interacción con la OTA (IOT-004).** Una imagen a prueba que retiene el CONNECT sin hora no se revierte por
  eso a la anterior (que conectaría sin comprobar la vigencia): ver ADR-14, con sus límites.
- **`CONFIG_MBEDTLS_HAVE_TIME_DATE`: no se habilita por ahora.** Los entornos `esp32dev` y `demo` enlazan las
  librerías precompiladas de Arduino-ESP32 3.3.12 (su `sdkconfig` trae `# CONFIG_MBEDTLS_HAVE_TIME_DATE is
  not set`); cambiarlo exige `custom_sdkconfig`, es decir, la compilación híbrida de pioarduino, que
  descarga ESP-IDF y recompila el framework. `produccion` ya la usa y técnicamente admite la opción en
  `seguridad_produccion.sdkconfig`, pero (1) no se ha compilado ni ensayado con ella; (2) mbedTLS usaría la
  hora del sistema, que SNTP fija aunque `core::evaluarSincronizacion` (IOT-007) haya descartado el salto,
  mientras que la comprobación propia usa la base filtrada; y (3) sin hora rechazaría todo handshake
  (también el HTTPS de la OTA), que es igual de seguro que la espera actual. Queda como refuerzo opcional
  de `produccion`, pendiente de compilarlo y ensayarlo en banco; la comprobación de `core::evaluarVigencia`
  sigue siendo el control en todos los entornos.
- **Riesgo aceptado.** SNTP no está autenticado: una hora falsa en la primera sincronización del arranque
  puede hacer parecer vencido un certificado vigente. El efecto es que el nodo no conecta (las lecturas
  siguen en LittleFS), no que acepte un broker ajeno: la CA y el nombre se validan sin depender del reloj.
- **Salida futura.** Fuente de tiempo autenticada (NTS o la hora del backend por el canal TLS).

## ADR-13 · Firmware de producción endurecido (IOT-001)

- **Contexto.** Con acceso físico al nodo, `esptool.py read_flash` volcaba el token MQTT, la clave Wi-Fi y
  el buffer de lecturas en claro; también permitía grabar un firmware modificado o cambiar la CA de
  LittleFS para redirigir el nodo a otro broker.
- **Decisión.** Entorno `produccion` aparte (los de desarrollo no cambian) que recompila el framework con
  `custom_sdkconfig` (`seguridad_produccion.sdkconfig`): Secure Boot v2 con firma **externa** (la clave
  no pasa por la máquina de compilación), Flash Encryption *release*, NVS Encryption, modo de descarga
  UART desactivado, tabla de particiones en `0x10000` (`partitions_produccion.csv`, LittleFS cifrada) y
  CA del broker **embebida** en la imagen firmada (`scripts/embeber_ca.py`; sin CA no compila). El core
  deja de guardar su propia copia de SSID y clave (`WiFi.persistent(false)`).
- **Nombre del fragmento.** No puede llamarse `sdkconfig.produccion`: PlatformIO escribe ahí el
  sdkconfig completo del entorno, lo sobrescribiría y la compilación híbrida entraría en bucle.
- **Irreversible.** El primer arranque quema eFuses: procedimiento en `docs/seguridad_produccion.md`,
  solo en ESP32 v3.0+ y primero en una placa de laboratorio.
- **Verificado.** `pio run -e produccion` compila sin avisos del código propio (con una CA de
  prueba). El sdkconfig generado confirma Secure Boot v2, verificación de firma en las actualizaciones
  (`SECURE_SIGNED_ON_UPDATE`), Flash Encryption *release*, descarga UART desactivada, NVS Encryption,
  anti-rollback y la tabla en `0x10000`; los binarios salen sin firmar. Sin `root_ca.pem` la compilación
  se detiene. El aviso de `gen_esp32part` sobre el nombre `littlefs` es el mismo de desarrollo: la etiqueta
  es la que monta el firmware.
- **Pendiente en hardware.** Primer arranque con cifrado en sitio, montaje de LittleFS sobre la partición
  cifrada y aprovisionamiento por consola con NVS Encryption.

## ADR-14 · Actualización OTA verificada con vuelta atrás (IOT-004)

- **Contexto.** El nodo solo se actualizaba por USB y el backend daba por instalada una versión que nadie
  había descargado. Con Secure Boot y la descarga UART desactivada (ADR-13) el USB deja de ser opción.
- **Orden.** El backend publica en `farmacias/<device_id>/ota` (solo él puede: ACL) la versión, una URL
  HTTPS, la SHA-256 y el tamaño de la imagen. El nodo la valida (`core::parsearOrdenOTA`, pruebas nativas):
  es para él, la versión es posterior a la que corre y la URL, la huella y el tamaño son válidos.
- **Descarga.** Con la CA de confianza del nodo (embebida en producción), sin seguir redirecciones, con
  `Content-Length` igual al anunciado y la SHA-256 calculada por partes mientras se escribe en la otra
  partición; si no coincide, la imagen nunca se activa. En producción `esp_ota_end` y el bootloader exigen
  además la firma de Secure Boot. Ninguna espera bloquea más que el plazo del watchdog (`static_assert`);
  la captura sigue en su tarea durante la descarga.
- **Vuelta atrás.** `verifyRollbackLater()` deja la imagen nueva *a prueba*: se confirma cuando captura una
  lectura y conecta con el broker; si no lo logra en 15 min se invalida y el bootloader vuelve a la
  anterior, que lo informa con `ota_revertida`. Una imagen a prueba no acepta otra OTA.
- **Sin hora SNTP durante la prueba (29/11/2026, HU-09 esc. 2).** La imagen que retiene el CONNECT por falta
  de hora (ADR-12) no podía conectar en un local sin NTP: a los 15 min se revertía a la anterior, que en las
  versiones previas conecta y envía el token sin comprobar la vigencia del certificado. La OTA deshacía sola
  la corrección. Ahora, si la imagen capturó, el tiempo con el CONNECT retenido sin hora no cuenta para el
  plazo (`core::evaluarArranque`, `DecisionArranque::ProrrogaSinHora`, pruebas nativas): ni se confirma ni se
  revierte, se registra una vez en el log y el plazo corre en cuanto llega la hora. Sin captura la imagen se
  revierte igual (está rota).
- **Límites de esa prórroga.** (1) El anti-rollback por `secure_version` NO lo cubre: el eFuse sube solo al
  confirmar la imagen (`esp_ota_mark_app_valid_cancel_rollback`), así que durante la prueba la anterior sigue
  siendo arrancable aunque la nueva tenga un `secure_version` mayor. (2) Un reinicio con la imagen aún a
  prueba (corte de energía, watchdog) hace que el bootloader la marque abortada y vuelva a la anterior: en un
  local sin NTP y con cortes, la reversión a la versión sin la corrección sigue siendo posible. Cerrarlo del
  todo exige confirmar la imagen sin conexión con el broker o no ofrecer la versión anterior como respaldo;
  **pendiente de decisión** (afecta a la garantía de vuelta atrás de IOT-004). (3) Mientras dure la prórroga
  el despliegue queda `enviado` en el backend. Hoy no es explotable: el nodo de campo no tiene OTA activa.
  (4) Solo cuenta como retenido el tiempo hasta la última vuelta de taskRed vista sin hora
  (`EsperaHoraCertificado::retenidoTotalMs`): si el WiFi cae y deja de intentarse el CONNECT, el plazo
  vuelve a correr y la imagen se revierte (revisión adversarial del 29/11/2026). (5) La prórroga **no
  tiene tope absoluto**: una imagen nueva cuya propia ruta de hora está rota (servidores NTP mal
  configurados en esa build, un fallo en `reintentarSNTP`, `epochAhora` que nunca da hora) captura, no
  conecta nunca y no se revierte sola; sin MQTT tampoco recibe otra OTA. Solo sale con un reinicio
  (corte de energía, watchdog o `reiniciar` por consola), que vuelve a la anterior, y el despliegue queda
  `enviado` para siempre (el backend no lo caduca). El nodo no puede distinguir ese caso de un local sin
  NTP. **Pendiente de decisión del equipo:** un tope absoluto de prórroga (p. ej. 24 h o N × 15 min)
  tras el cual se revierte registrando el motivo, sabiendo que en un local sin NTP eso vuelve a la
  versión que conecta sin comprobar la vigencia del certificado; o caducar en el backend los
  despliegues `enviado` y mostrarlo en el frontend; o ambas. El firmware hoy prorroga sin límite.
- **Resultado.** Solo el nodo cierra el despliegue en el backend (`ota_confirmada`, `ota_fallida`,
  `ota_rechazada`, `ota_revertida`).
- **Verificado.** Pruebas nativas de la orden, versiones, SHA-256 por partes (vectores FIPS) y decisión de
  arranque; `esp32dev`, `demo` y `produccion` compilan. La aplicación ocupa el 88-90 % de su partición
  (1280 KB, ADR-18), y la imagen firmada de producción añade un bloque de firma de 4 KB.
- **Pendiente en hardware.** Descarga real contra un servidor HTTPS, reinicio, confirmación y reversión
  forzada (imagen que no conecta) en una placa de laboratorio.

## ADR-15 · Certificado de cliente por nodo (IOT-006)

- **Contexto.** El token MQTT es un secreto portátil: copiado del nodo o de un registro, permite suplantar
  al nodo desde cualquier equipo. BE-002 hizo efectiva la revocación y IOT-001 lo cifra en la NVS, pero no
  lo liga al hardware.
- **Decisión.** TLS mutuo opcional y gradual. El nodo genera una clave EC P-256 con mbedTLS (`tls csr`,
  solo con la radio encendida para que el RNG sea aleatorio de verdad), la guarda en NVS y exporta solo la
  CSR con `CN=<device_id>`. El certificado firmado por la CA de dispositivos se instala con
  `tls certificado <base64>` y se valida antes de guardarlo: misma clave, un único CN igual al device_id y,
  si declara usos extendidos, `clientAuth` (`src/tls/IdentidadTLS.cpp`). Al arrancar se vuelve a validar;
  si no sirve, el nodo conecta sin él.
- **Broker y backend.** EMQX local pide certificado (`verify_peer`, sin exigirlo). La identidad del nodo la
  fija la autenticación integrada de EMQX (usuario = device_id, contraseña = token). El backend emite y
  expulsa sesiones por API; el usuario lo crea o retira el backend solo en EMQX 5 completo o Dedicated, y a
  mano en la consola en EMQX Serverless (cuya API no tiene endpoints de usuarios). Revocar o rotar sigue
  cortando al nodo. El backend ya no contrasta el CN
  del certificado con el device_id: la vinculación certificado–dispositivo solo sería exigible fuera de
  EMQX Serverless, con la configuración del listener y de la autorización del broker.
- **Verificado.** En el equipo de desarrollo, con la misma versión de mbedTLS del core (3.6.6): clave, CSR
  aceptada por OpenSSL, firma con `infra-local/scripts/firmar_csr_nodo.sh` (CA EC y RSA) y validación de
  certificado válido, sin usos extendidos, de servidor, de otro CN, de otra clave y con dos CN. Pruebas
  nativas del paso base64 → PEM; `esp32dev` y `demo` compilan.
- **Límites.** La documentación de EMQX Cloud lista la autenticación X.509 también para Serverless, pero no se
  ha probado en la instancia real: hasta verificarlo, en producción los nodos se autentican con usuario y token. La aplicación ocupa ya ~93 % (demo ~95 %) de su partición: la
  próxima funcionalidad grande obliga a revisar el reparto de la flash o recortar dependencias.
- **Pendiente en hardware.** Generación de la clave y handshake mutuo contra el EMQX local.

## ADR-16 · Integridad del buffer de lecturas: CRC32 + Flash Encryption, sin HMAC (IOT-009)

- **Contexto.** Cada registro del buffer lleva un CRC32, que detecta errores accidentales pero no una
  manipulación: con acceso a la flash se podía alterar una lectura pendiente y recalcular el CRC.
- **Análisis.** Un HMAC por registro necesita una clave en el propio nodo. Sin Flash Encryption esa clave
  se lee con la misma facilidad que el buffer, así que no añade protección; con Flash Encryption *release*
  (ADR-13) la descarga UART y JTAG están desactivadas y la única vía es desoldar la memoria. Ahí, cambiar
  un bloque cifrado produce 32 bytes pseudoaleatorios al descifrar, que el CRC32 rechaza (probabilidad de
  pasar 2⁻³²) y el registro va a cuarentena; reponer un bloque cifrado antiguo de la misma dirección
  devuelve una lectura ya enviada, con su `boot_id`/`seq_no` original, que el backend descarta como
  duplicada, y la lectura sustituida aparece como hueco de secuencia. Ninguna de las dos altera la
  evidencia sin dejar rastro. El canal ya está autenticado: TLS, token y certificado de cliente por nodo
  (ADR-15), ACL por tópico y acuse con prueba de contenido (IOT-008).
- **Decisión.** No se cambia el formato del registro (evita perder el buffer de los nodos en campo al
  actualizar). La protección depende de que la flash esté cifrada, así que el nodo lo informa en cada
  `arranque` (`flash_cifrada`, `arranque_seguro`) y en `estado`, y avisa en el log si no lo está.
- **Salida futura.** Si el modelo de amenazas lo exige, firmar cada registro al capturarlo con la clave
  del nodo de ADR-15 (ECDSA P-256) y verificar en el backend con su certificado.

## ADR-17 · Token de relevo para rotar sin cortar al nodo legítimo (HU-44, A-1)

- **Contexto.** EMQX guarda una sola contraseña por usuario. En Serverless el administrador la cambia a
  mano en la consola. Con un único token, cualquier orden deja al nodo legítimo sin conexión un rato: si se
  cambia primero el broker, el nodo no entra hasta que alguien le escriba el token nuevo por la consola
  serie; si se cambia primero el nodo, no entra hasta que se actualice el broker. Las lecturas no se
  pierden (quedan en LittleFS), pero el tablero pasa a SIN_DATOS.
- **Decisión.** El nodo admite un segundo token en NVS, `mqtt_relevo`, que se carga **antes** de cambiar el
  broker. Con un relevo cargado, el nodo lo prueba **primero** en cada conexión (`core::elegirTokenConexion`).
  Si el broker lo acepta, lo promueve a `mqtt_token`, **borra el token anterior en ese momento** y publica
  `credencial_rotada` con `origen: relevo`: el anterior nunca queda como respaldo. Si el broker rechaza el
  relevo por credencial (CONNACK 4 «bad user name or password» o 5 «not authorized», MQTT 3.1.1), la consola
  aún no cambió: el nodo entra con el vigente sin reiniciar y vuelve a probar el relevo en la siguiente
  reconexión. Mientras siga conectado con el vigente y haya un relevo, cada 5 min cierra la sesión con un
  DISCONNECT ordenado para probarlo (`sondearRelevo`), por si el backend no pudo expulsar la sesión al
  confirmar la consola: cambiar la contraseña en EMQX no cierra las sesiones abiertas.
- **Canal.** Consola serie protegida con la clave de servicio (IOT-002), no un mensaje MQTT: el token nunca
  viaja por la red ni queda en el broker, y una ACL mal puesta no permitiría entregar tokens a otro nodo.
- **Procedimiento de rotación (orden).**
  1. Backend: `POST /api/dispositivos/{id}/credenciales/rotar` → token nuevo (se muestra una vez; queda
     `broker_pendiente = aprovisionar`).
  2. Nodo: `desbloquear <clave_servicio>` y `nvs set mqtt_relevo <token nuevo>`.
  3. Consola de EMQX: cambiar la contraseña del usuario `<device_id>` por el token nuevo.
  4. Backend: `POST /api/dispositivos/{id}/broker/confirmar`. El backend expulsa la sesión; el nodo
     reconecta, prueba el relevo, el broker lo acepta y el nodo borra el token viejo (evento
     `credencial_rotada`, `origen: relevo`).
  Si la rotación fue por **compromiso** (`causa: compromiso`), desde el paso 1 el backend retiene la
  telemetría sin acuse: el nodo la conserva en LittleFS. La retención **no** termina en el paso 4: el
  administrador puede confirmar sin haber cambiado la consola, y entonces el broker seguiría aceptando el
  token filtrado. Termina cuando el nodo responde un desafío (nonce) firmado con HMAC-SHA256 sobre una clave
  derivada del token **de su sesión** (`core::respuestaPosesion`, contrato 2.1). Si el broker rechazó el
  relevo, el nodo está conectado con el token anterior, la firma no coincide y la retención sigue.
  Mientras dura, con el drenaje detenido, el nodo publica `lectura_vigente` con su última captura (una vez
  por lectura) para que el backend aplique la regla 2-8 °C (Backend
  `docs/operacion/HU-44_rotacion_y_revocacion.md`).
- **Revocación.** No usa relevo: se retira el usuario en la consola y el backend rechaza la telemetría del
  nodo mientras tanto (revocación a nivel de aplicación).
- **Verificado.** Pruebas nativas de la decisión (`test_credenciales.cpp`) y de la prueba de posesión
  (`test_posesion.cpp`: vectores de RFC 4231 y la misma firma que calcula el backend); `esp32dev`, `demo` y
  `produccion` compilan. En hardware (27/10/2026) contra el EMQX local con el backend en modo manual,
  firmware `a220a80`: rotación preventiva y por compromiso completas, relevo rechazado con la consola
  pendiente y aceptado al confirmar, 28/28 lecturas retenidas entregadas
  (`docs/evidencias/HU-44_rotacion_relevo_evidencia.md`). Esa prueba es anterior a la prueba de posesión
  (`1aea6bd`, `83d8f78`).
  **Pendiente:** la prueba de posesión y las pruebas C-G en banco, y el ciclo completo contra EMQX Cloud
  Serverless editando la consola real (Backend `docs/evidencias/HU-44_evidencia.md`).

## ADR-18 · Particiones de 4 MB: más espacio de aplicación para OTA, LittleFS medido (A-2)

- **Contexto.** Con app0/app1 de 1216 KB la imagen ocupaba el 92,6-94,8 % de su partición
  (`produccion`, `esp32dev`, `demo`). Con ese margen (≈ 65-90 KB) una OTA con algo más de código podía no
  caber, y la OTA exige que la imagen nueva entre en la otra ranura. LittleFS tenía 1600 KB, más de lo que
  usa el buffer.
- **Cálculo de B.** El buffer de 30 000 lecturas son 300 segmentos de 100 × 40 B = 4000 B; cada uno ocupa
  un bloque de 4096 B. A eso se suman la reserva libre que exige `guardar` (16 KB, `BUFFER_RESERVA_BYTES`)
  y 16 bloques para metadatos de directorio (300 entradas) y copia en escritura:
  `core::bytesMinimosParticion` = (300 + 16) × 4096 + 16 384 = **1 310 720 B (1280 KB)**. Con menos, la
  cola se satura antes de su capacidad nominal (rechaza escribir cuando quedan < 16 KB libres).
- **Decisión.** `partitions.csv`: app0/app1 **1280 KB** (`0x140000`), LittleFS **1472 KB** (`0x170000`,
  48 bloques de holgura). `partitions_produccion.csv` (tabla en `0x10000` y `nvs_keys`): app0/app1
  1280 KB, LittleFS **1408 KB** (`0x160000`, 32 bloques de holgura). `OTA_TAMANO_MAXIMO` = `0x140000` en el
  nodo y en el backend.
- **Resultado.** `esp32dev` 88,8 %, `demo` 90,1 %, `produccion` 88,1 % (1 154 399 B, medido con una CA
  pública temporal). Margen para OTA: 126-156 KB.
- **Medición en el nodo.** `estado_nodo` publica `fs_total_bytes` (B real de LittleFS montado) y
  `fs_libres_bytes`. Al arrancar, el nodo registra un error si B < 1280 KB. El Paper debe citar el
  `fs_total_bytes` del nodo del piloto y N = 30 000 (o ⌊(B − reserva − metadatos)/4096⌋ × 100 si B fuese
  menor).
- **Costo.** Cambiar la tabla exige flasheo por USB (una OTA no la cambia) y borra LittleFS. Se hace ahora,
  antes del piloto y antes de quemar los eFuses del entorno `produccion`.
- **Medido en la placa (27/10/2026).** `fs_total_bytes = 1 507 328 B` (1472 KB) en el primer `estado_nodo`;
  con la CA local, `esp32dev` 88,9 %, `demo` 90,2 %, `produccion` 88,0 %
  (`docs/evidencias/HU-44_rotacion_relevo_evidencia.md`, sección 6).
- **Pendiente en hardware.** Llenar el buffer hasta la saturación para confirmar que entran las 30 000
  lecturas.
- **Llenado rápido en el banco.** A intervalo real, 30 000 lecturas tardan días (a 10 s, unas 83 h). El
  comando de consola `buffer llenar <n>` (y `buffer cancelar`) escribe `n` registros **sintéticos** desde la
  tarea de captura, en tandas de 20 cada 50 ms, sin pasar de la capacidad. Cada uno copia la última captura
  real con 5,00 °C y `"simulated": true`, y sigue el `seq_no` del arranque.
  - Solo existe en `esp32dev` (`COMANDOS_BANCO=1`). `demo` y `produccion` lo anulan con
    `-UCOMANDOS_BANCO`, y `config.h` corta la compilación si llegara a activarse con
    `EXIGIR_CA_EMBEBIDA`.
  - El backend solo acepta lecturas `simulated` de un dispositivo dado de alta como demo (BE-015). El ensayo
    se hace con un `device_id` de banco aparte; así los sintéticos nunca entran en la curva del equipo real.
    En un equipo normal se rechazan y el nodo los pasa a cuarentena.
  - Cada uso se informa como `config_modificada` (`clave` = `buffer_sintetico`), y la consola lo marca como
    comando que modifica (exige `desbloquear` si hay clave de servicio).
  - `buffer cancelar` deja la orden en un buzón atómico (`core::BuzonLlenadoBanco`). Solo la tarea de
    captura escribe el contador, así que la cancelación no se pierde aunque llegue a mitad de una tanda;
    la confirma esa tarea con `[BANCO] llenado cancelado`.
- **Cambio de identidad para el ensayo.** Los registros en cola no llevan `device_id`: el nodo lo agrega al
  enviarlos. Con lecturas reales en cola, cambiar a la identidad de banco las enviaría como del equipo de
  banco; al volver, los sintéticos pendientes irían a cuarentena (BE-015). El orden es obligatorio:
  1. vaciar la cola con la identidad real (`pendientes=0` en `estado`);
  2. `nvs set device_id ESP32_BANCO_01` y reiniciar;
  3. `buffer llenar 30000` con el broker caído y medir la saturación;
  4. reconectar y vaciar: la consola imprime `[BANCO] drenados=N pendientes=P/C` cada 1000 entregas, y el
     log serie con hora da la duración;
  5. con la cola vacía, `nvs set device_id ESP32_FARMACIA_01` y reiniciar.
  - `nvs set device_id` se rechaza mientras haya lecturas pendientes. `nvs set device_id <id> forzar` lo
    permite, y `config_modificada` lleva entonces `pendientes_forzados`. Reescribir el MISMO id se acepta
    siempre: no cambia la identidad, y el aprovisionamiento lo reenvía con lecturas ya capturadas desde el
    arranque.
  - Si el ensayo se corta a medias, `buffer descartar` detiene el llenado, espera a que la tarea de captura
    lo confirme y borra la cola por tandas de 10 segmentos, para no pasar el watchdog de 5 s. Lo que se
    capture después del comando no se borra. Tampoco la cuarentena ni los registros retenidos en su segmento
    (ADR-02): son rechazos, no pendientes; su segmento sale de la FIFO pero sigue en flash hasta que pasan a
    la cuarentena (`test_descartar_conserva_los_retenidos_del_segmento_de_cabeza`). Se informa como
    `config_modificada` (`accion` = `descartar`, `registros`).
  - Mientras dura el ensayo, `ESP32_FARMACIA_01` no publica y el backend abre «Sin datos». Es esperado: se
    anota en la evidencia con la hora de inicio y de fin.

## ADR-19 · H1: plazos con unidad, watchdog que cubre el intento y diagnóstico persistente (HU-08, HU-06, HU-09)

- **Defecto.** `MQTTManager::configurar()` llamaba a `_tls.setTimeout(TLS_HANDSHAKE_TIMEOUT_MS / 1000)`.
  En Arduino-ESP32 3.x `Stream::setTimeout()` va en **milisegundos**: el `connect()` TCP y cada lectura o
  escritura del socket tenían 10 ms. Con el broker fuera de la red local los intentos fallaban al
  instante o quedaban en tramos que el watchdog (30 s) no cubría, y el nodo reiniciaba en bucle por
  TASK_WDT; el estado de diagnóstico vivía en RAM y se perdía en cada reinicio.
- **Firmas verificadas en el paquete fijado** (framework-arduinoespressif32 3.3.12):
  `Stream::setTimeout(unsigned long)` → ms, que `NetworkClientSecure::connect()` pasa a
  `start_ssl_client()` como plazo del `select()` del connect y como SO_RCVTIMEO/SO_SNDTIMEO;
  `NetworkClientSecure::setHandshakeTimeout(unsigned long)` → s (lo multiplica por 1000);
  `MQTTClient::setTimeout(int)` (256dpi/MQTT 2.5.3) → ms. `core/PlazosConexion.h` define cada plazo con la
  unidad en el nombre (`PLAZO_CLIENTE_TLS_MS`, `PLAZO_HANDSHAKE_TLS_S`, `PLAZO_COMANDO_MQTT_MS`) y
  `static_assert` de rango; `test_mqtt_manager_pasa_cada_plazo_en_su_unidad` revisa el código fuente de
  `MQTTManager.cpp` y falla con la división por 1000 de antes.
- **Watchdog.** Peor bloqueo de `MQTTClient::connect()`: DNS de lwIP (7 s por servidor × 3 servidores,
  `DNS_MAX_RETRIES = 4`, `CONFIG_LWIP_DNS_MAX_SERVERS = 3`) + TCP 10 s + handshake 10 s + una lectura
  bloqueada de 10 s (el bucle del handshake revisa su plazo entre llamadas a mbedTLS) + CONNACK 5 s =
  56 s. Plazo del watchdog = 60 s, igual al keep-alive. `conectar()` alimenta el watchdog entre el CONNECT
  y cada SUBACK.
- **Diagnóstico persistente (HU-08 esc. 3).** `core::SeguimientoReconexion` lleva el episodio (intentos
  fallidos de Wi-Fi y de broker, desde cuándo, reinicios en medio, etapa del último fallo) y lo guarda en
  NVS (`reconexion`, 44 B con CRC32): al abrirlo, al cruzar el umbral, al cerrarlo, al contar un reinicio
  y, entre medias, como mucho cada 60 s de uptime. Viaja en cada `estado_nodo` (`reconexion_*`) y, si llegó
  al umbral o hubo reinicios, en `wifi_reconexion_prolongada` al volver la sesión.
- **Pendiente en hardware.** Ver `docs/evidencias/H1_validacion_en_hardware_pendiente.md`.

## ADR-20 · Puerta persistente, rango real de pendientes, recuperación del SHT31 y desconexión ordenada

- **HU-04 / HU-35.** Los cambios de puerta iban a la cola de eventos en RAM (24 entradas compartidas): un
  reinicio o una desconexión larga los perdía. Ahora `core::BitacoraPuerta` los guarda en
  `/tt/puerta.bin` (reescritura entera, atómica al cerrar en LittleFS, con CRC32) antes de publicarlos;
  solo el PUBACK los retira. Capacidad 200 (cabe en un bloque de 4 KB); llena, conserva los existentes y
  cuenta el descarte (`estado_nodo.puerta_descartados`), como el buffer de lecturas. El evento `puerta`
  lleva el `boot_id` y el `uptime_s` del arranque en que ocurrió el cambio: `occurred_at` es la hora del
  cambio (null si ese arranque no tuvo SNTP).
- **HU-48 esc. 1.** `estado_nodo` publica `pendientes_desde` y `pendientes_hasta` (captured_at del
  pendiente más antiguo y del más nuevo, misma regla que la telemetría; null sin hora honesta). El
  backend ya los acepta y deja de estimar el rango.
- **HU-02.** Tras 3 mediciones seguidas sin comunicación (sin ACK, timeout o CRC en T y HR) el driver
  libera el bus I²C (hasta 9 pulsos de SCL y STOP, UM10204 §3.1.16) y reinicia el SHT31 (`begin()`).
  `estado_nodo.sht31_recuperaciones` cuenta las veces.
- **HU-13 esc. 2.** Antes de un DISCONNECT voluntario sin evento propio (rotación de token, prueba del
  relevo, reversión OTA) el nodo publica `desconexion_ordenada` con `motivo`. El backend debe admitir el
  tipo en `contrato_v1.EventoV1`; mientras no lo haga lo descarta con un aviso en su log, sin efecto.
  `-DPUBLICAR_DESCONEXION_ORDENADA=0` lo apaga. El reinicio por consola (`reinicio_manual`) y la
  instalación OTA (`ota_instalada`) ya avisaban antes de desconectar.
- **Buffer MQTT.** `MQTT_BUFFER_BYTES` pasa de 1024 a 1536 B: el `estado_nodo` de peor caso con
  `device_id` de 50 caracteres ocupa ~1,2 KB (prueba `test_estado_nodo_peor_caso_cabe_en_backend_y_en_mqtt`).
  Cuesta 1 KB más de heap (dos buffers).

