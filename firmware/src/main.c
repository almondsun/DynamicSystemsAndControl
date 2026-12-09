/* =============================================================================
 * main.c — Firmware del Buck Rev C (NUCLEO-L432KC)
 * =============================================================================
 *
 * QUÉ HACE: puesta en marcha en lazo abierto y el PI de la Entrega 4 en lazo
 * cerrado, todo manejado desde una consola serie (115200 8N1; 'h' = ayuda).
 *
 * CÓMO ESTÁ ORGANIZADO EL FIRMWARE (orden sugerido para estudiarlo)
 *
 *   control.c  sección 5 (pi_update) y 7 (control_on_sample)  <- EL CONTROL
 *   hw.c       sección 5 (PWM) y 6 (ADC disparado por TIM1)   <- EL MUESTREO
 *   main.c     este archivo: arranque, consola y lazo principal
 *
 *   Guía con orden de lectura y preguntas probables: firmware/GUIA_ESTUDIO.md
 *
 *   Hay DOS "hilos" de ejecución:
 *
 *   1) Interrupción del ADC, cada 50 us (20 kHz), prioridad máxima:
 *        TIM1 inicia el periodo -> ADC mide VOUT y VIN -> control_on_sample()
 *        -> protecciones -> PI -> nuevo d en CCR1 (se aplica el periodo siguiente)
 *
 *   2) Lazo principal (main), sin plazos estrictos:
 *        alimenta el watchdog, atiende comandos de la consola, avisa de
 *        disparos, hace la rampa de d en lazo abierto, imprime 'log' y 'dump'.
 *
 *   El PI NO corre en main: si la consola se demora, el control no se entera.
 *
 * SEGURIDAD
 *   - Al arrancar: PWM apagado, cargas apagadas y PI apagado.
 *   - Lazo abierto: d sube en rampa (1 % cada 20 ms) y se limita a 0.85; los
 *     escalones sin rampa ('step') son de 0.15 como máximo.
 *   - El PI arranca sin salto, con rampa de referencia de 0.05 V/ms y solo si
 *     hay VIN.
 *   - La interrupción del ADC apaga el PWM si VOUT > 8.5 V, VIN > 13 V o
 *     VIN < 9 V durante 3 ms.
 *   - Watchdog de 0.5 s. Cualquier reinicio deja Q1 apagado por hardware (R2).
 *
 * CONTENIDO DEL ARCHIVO
 *   1. Constantes y estado de lazo abierto
 *   2. Ayudas para imprimir
 *   3. Lectura de argumentos
 *   4. Cambios de estado (apagar, marcar evento)
 *   5. Comandos de la consola            <- 'pi', 'v', 'a', 'b' son los de la demo
 *   6. Tabla de comandos e intérprete
 *   7. Tareas del lazo principal
 *   8. main(): arranque y lazo infinito
 *
 * SECUENCIA DE LA DEMO (lo mismo que hace laboratorio/scripts/run_suite.py)
 *   a 1          carga nominal de 6 Ω (7.2 Ω ‖ 36 Ω)
 *   pi on        arranque suave hasta 6 V
 *   (pi off)     'cal' solo se acepta en lazo abierto
 *   cal 5.991    calibra VOUT con la lectura del multímetro
 *   (pi on)
 *   v 7 / v 6    escalón de referencia 6→7 V y regreso
 *   v 5 / v 6    escalón de referencia 6→5 V y regreso
 *   a 0 / a 1    carga +20 % (6 → 7.2 Ω) y regreso
 *   b 1 / b 0    carga −20 % (6 → 4.8 Ω) y regreso (¡corto: los inductores se calientan!)
 *   dump         descarga el registro del último evento
 *   x            apagado inmediato
 */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "hw.h"

/* ============================================================================
 * 1. CONSTANTES Y ESTADO DE LAZO ABIERTO
 * ========================================================================== */

#define FW_VERSION         "2.0"
#define RAMP_COUNTS_PER_MS 2u   /* 2/4000 por ms = 1 % cada 20 ms */
#define STEP_MAX_COUNTS    600u /* 600/4000 = 0.15: escalón máximo de 'step' */
#define LOG_MIN_PERIOD_MS  10u
#define LOG_MAX_PERIOD_MS  60000u
#define LINE_MAX           48u  /* largo máximo de un comando */
#define OUT_MAX            192u /* largo máximo de una línea impresa */
#define TS_US              50   /* periodo PWM nominal para el eje de tiempo de 'dump' */

/* Verificación en tiempo de compilación: el límite de d no puede pasar del periodo. */
_Static_assert(PWM_MAX_COUNTS <= PWM_PERIOD_COUNTS, "duty clamp above period");

static uint32_t duty_now;    /* lazo abierto: cuentas escritas en el timer */
static uint32_t duty_target; /* lazo abierto: objetivo de la rampa, en cuentas */
static uint32_t log_period_ms;
static uint32_t log_last_ms;
static uint32_t dump_next;   /* próxima fila de la captura por imprimir */
static bool dumping;

/* ============================================================================
 * 2. AYUDAS PARA IMPRIMIR
 * ========================================================================== */

/* printf hacia la consola serie. */
static void out(const char *fmt, ...)
{
    char buf[OUT_MAX];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) {
        hw_uart_write(buf, ((size_t)n < sizeof buf) ? (size_t)n : sizeof buf - 1u);
    }
}

/* cuentas -> "0.xxxx" (ciclo de trabajo con 4 decimales, sin usar float en printf) */
static const char *duty_str(uint32_t counts, char *buf, size_t len)
{
    const uint32_t d4 = (counts * 10000u + PWM_PERIOD_COUNTS / 2u) / PWM_PERIOD_COUNTS;
    snprintf(buf, len, "%lu.%04lu", (unsigned long)(d4 / 10000u), (unsigned long)(d4 % 10000u));
    return buf;
}

static uint32_t to_mv(float v) { return (v <= 0.0f) ? 0u : (uint32_t)(v * 1000.0f + 0.5f); }

/* mV -> "x.xxx" (voltios con 3 decimales) */
static const char *mv_str(uint32_t mv, char *buf, size_t len)
{
    snprintf(buf, len, "%lu.%03lu", (unsigned long)(mv / 1000u), (unsigned long)(mv % 1000u));
    return buf;
}

static void prompt(void) { out("> "); }

/* ============================================================================
 * 3. LECTURA DE ARGUMENTOS (todo lo que llega por la consola se valida)
 * ========================================================================== */

/* Número decimal dentro de [lo, hi]; rechaza texto, NaN e infinito. */
static bool parse_float(const char *s, float lo, float hi, float *v)
{
    if (s == NULL) {
        return false;
    }
    char *end = NULL;
    const float x = strtof(s, &end);
    if (end == s || *end != '\0' || !isfinite(x) || x < lo || x > hi) {
        return false;
    }
    *v = x;
    return true;
}

/* Ciclo de trabajo 0 … 0.85 -> cuentas del timer. */
static bool parse_duty(const char *s, uint32_t *counts)
{
    float d;
    if (!parse_float(s, 0.0f, 0.86f, &d)) { /* primero el rango, luego la conversión */
        return false;
    }
    const uint32_t c = (uint32_t)(d * (float)PWM_PERIOD_COUNTS + 0.5f);
    if (c > PWM_MAX_COUNTS) {
        return false;
    }
    *counts = c;
    return true;
}

/* "0" o "1". */
static bool parse_bit(const char *s, bool *on)
{
    if (s != NULL && (strcmp(s, "0") == 0 || strcmp(s, "1") == 0)) {
        *on = (s[0] == '1');
        return true;
    }
    return false;
}

/* ============================================================================
 * 4. CAMBIOS DE ESTADO
 * ========================================================================== */

/* Apagado total: sale del PI y lleva el PWM a 0 de inmediato. */
static void pwm_stop_now(void)
{
    control_force_open();
    hw_pwm_off();
    duty_now = 0u;
    duty_target = 0u;
}

/* EVENTO: invierte TRIG (dispara el osciloscopio) y pide una captura al
 * firmware. Así el AD3 y el registro interno quedan alineados en t = 0. */
static void mark_event(void)
{
    hw_trig_set(!hw_trig_get());
    control_mark_event();
}

/* Los comandos de lazo abierto no se permiten con el PI activo. */
static bool require_open(void)
{
    if (control_is_closed()) {
        out("ERROR: PI activo, usa 'pi off' primero\r\n");
        return false;
    }
    return true;
}

/* ============================================================================
 * 5. COMANDOS DE LA CONSOLA
 *    Cada comando es una función cmd_xxx(arg); la tabla de la sección 6 asocia
 *    el texto escrito con la función.
 * ========================================================================== */

/* h / ?  — ayuda */
static void cmd_help(const char *arg)
{
    (void)arg;
    static const char help[] =
        "Lazo abierto:\r\n"
        "  d <0-0.85>   duty con rampa 1 %/20 ms (ej: d 0.10)\r\n"
        "  step <d>     duty sin rampa, |cambio| <= 0.15, evento\r\n"
        "Lazo cerrado (PI Entrega 3):\r\n"
        "  pi on        arranca el PI sin salto; vref sube en rampa al objetivo\r\n"
        "  pi off       sale del PI y mantiene el duty actual en lazo abierto\r\n"
        "  v <3-7.5>    con PI: escalon de referencia (<= 1.5 V), evento\r\n"
        "               sin PI: objetivo para el proximo 'pi on' (inicial 6.0)\r\n"
        "Ambos:\r\n"
        "  x            APAGADO inmediato (PWM y PI)\r\n"
        "  a <0|1>      carga 36R (LSW_A), evento\r\n"
        "  b <0|1>      carga 24R (LSW_B), evento\r\n"
        "  t <0|1>      TRIG manual\r\n"
        "  s            estado\r\n"
        "  log <ms>     CSV t_ms,vref_mV,d,vin_mV,vout_mV (10-60000, 0 = off)\r\n"
        "  dump         CSV de la ultima captura (100 ms por periodo PWM, 10 ms antes)\r\n"
        "  cal <V>      calibra VOUT con la lectura del multimetro\r\n"
        "  vmin <0|1>   proteccion VIN baja (1 = activa)\r\n"
        "Evento = invierte TRIG y dispara una captura.\r\n";
    hw_uart_write(help, sizeof help - 1u); /* más largo que el buffer de out() */
}

/* s  — estado: modo, referencia, d, VIN, VOUT, cargas, calibración */
static void cmd_status(const char *arg)
{
    (void)arg;
    char a[12];
    char b[12];
    char c[12];
    char e[12];
    out("Modo %s  vref %s V (actual %s)  d=%s  objetivo LA %s\r\n", control_is_closed() ? "PI" : "LAZO ABIERTO",
        mv_str(to_mv(control_vref_target()), a, sizeof a), mv_str(to_mv(control_vref_now()), b, sizeof b),
        duty_str(control_duty_counts(), c, sizeof c), duty_str(duty_target, e, sizeof e));
    out("VIN=%s V  ", mv_str(to_mv(control_vin_v()), a, sizeof a));
    out("VOUT=%s V  VDDA=%lu mV  cal=%lu ppm  A=%d B=%d TRIG=%d vmin=%d\r\n",
        mv_str(to_mv(control_vout_v()), b, sizeof b), (unsigned long)control_vdda_mv(),
        (unsigned long)(control_vout_cal() * 1e6f + 0.5f), hw_load_get(LOAD_SW_A), hw_load_get(LOAD_SW_B),
        hw_trig_get(), control_vin_low_guard());
    out("muestras=%lu  t=%lu ms\r\n", (unsigned long)control_sample_count(), (unsigned long)hw_millis());
}

/* d 0.60  — LAZO ABIERTO: fija el objetivo; open_loop_tick() hace la rampa */
static void cmd_duty(const char *arg)
{
    uint32_t c;
    if (!require_open()) {
        return;
    }
    if (!parse_duty(arg, &c)) {
        out("ERROR: d 0..0.85\r\n");
        return;
    }
    duty_target = c;
    out("OK\r\n");
}

/* step 0.70  — LAZO ABIERTO: escalón de d sin rampa (identificación de la planta) */
static void cmd_step(const char *arg)
{
    uint32_t c;
    if (!require_open()) {
        return;
    }
    if (!parse_duty(arg, &c)) {
        out("ERROR: step 0..0.85\r\n");
        return;
    }
    if (duty_now != duty_target) {
        out("ERROR: espera a que termine la rampa\r\n");
        return;
    }
    const uint32_t delta = (c > duty_now) ? c - duty_now : duty_now - c;
    if (delta > STEP_MAX_COUNTS) {
        out("ERROR: escalon mayor a 0.15, usa 'd'\r\n");
        return;
    }
    duty_now = c;
    duty_target = c;
    hw_pwm_set_counts(c);
    mark_event();
    out("OK\r\n");
}

/* pi on / pi off  — cerrar o abrir el lazo */
static void cmd_pi(const char *arg)
{
    if (arg != NULL && strcmp(arg, "on") == 0) {
        if (control_is_closed()) {
            out("PI ya activo\r\n");
        } else if (control_pi_start(control_vref_target())) {
            duty_target = duty_now; /* detiene cualquier rampa de lazo abierto */
            mark_event();           /* registra el arranque suave */
            out("OK: PI activo, vref en rampa hacia el objetivo\r\n");
        } else {
            out("ERROR: VIN < 10.5 V, enciende la fuente (o 'vmin 0' para probar sin potencia)\r\n");
        }
    } else if (arg != NULL && strcmp(arg, "off") == 0) {
        duty_now = control_pi_stop();
        duty_target = duty_now;
        out("OK: lazo abierto, duty mantenido. 'd 0.10' o 'x' para bajar\r\n");
    } else {
        out("ERROR: pi on | pi off\r\n");
    }
}

/* v 7  — con PI: ESCALÓN de referencia (ensayos 1 y 2). Sin PI: objetivo del próximo 'pi on'. */
static void cmd_vref(const char *arg)
{
    float v;
    if (!parse_float(arg, CONTROL_VREF_MIN_V, CONTROL_VREF_MAX_V, &v)) {
        out("ERROR: v 3.0..7.5\r\n");
        return;
    }
    if (!control_is_closed()) {
        control_set_vref_target(v);
        out("OK: objetivo para 'pi on'\r\n");
        return;
    }
    hw_trig_set(!hw_trig_get()); /* TRIG en el mismo instante del escalón */
    if (control_vref_step(v)) {
        out("OK\r\n");
    } else {
        hw_trig_set(!hw_trig_get()); /* escalón rechazado: TRIG vuelve a su nivel */
        out("ERROR: escalon mayor a 1.5 V o rampa en curso\r\n");
    }
}

/* x  — APAGADO inmediato */
static void cmd_x(const char *arg)
{
    (void)arg;
    pwm_stop_now();
    out("PWM OFF, PI OFF\r\n");
}

/* a 0|1, b 0|1  — conecta o desconecta una carga y marca el evento (ensayos 3 y 4):
 *   A=1 B=0 -> 6 Ω nominal;  A=0 -> 7.2 Ω (+20 %);  A=1 B=1 -> 4.8 Ω (−20 %) */
static void cmd_load(load_sw_t sw, const char *arg)
{
    bool on;
    if (!parse_bit(arg, &on)) {
        out("ERROR: usa 0 o 1\r\n");
        return;
    }
    hw_load_set(sw, on);
    mark_event();
    out("OK\r\n");
}

static void cmd_load_a(const char *arg) { cmd_load(LOAD_SW_A, arg); }
static void cmd_load_b(const char *arg) { cmd_load(LOAD_SW_B, arg); }

/* t 0|1  — TRIG manual */
static void cmd_trig(const char *arg)
{
    bool on;
    if (!parse_bit(arg, &on)) {
        out("ERROR: t 0|1\r\n");
        return;
    }
    hw_trig_set(on);
    out("OK\r\n");
}

/* log 100  — imprime una fila CSV cada 100 ms (0 = apagado) */
static void cmd_log(const char *arg)
{
    char *end = NULL;
    const unsigned long ms = (arg != NULL) ? strtoul(arg, &end, 10) : 0ul;
    if (arg == NULL || end == arg || *end != '\0' ||
        (ms != 0ul && (ms < LOG_MIN_PERIOD_MS || ms > LOG_MAX_PERIOD_MS))) {
        out("ERROR: log 0 o 10..60000\r\n");
        return;
    }
    log_period_ms = (uint32_t)ms;
    log_last_ms = hw_millis();
    if (ms != 0ul) {
        out("t_ms,vref_mV,d,vin_mV,vout_mV\r\n");
    }
}

/* dump  — empieza a imprimir la última captura (dump_tick() la imprime por filas) */
static void cmd_dump(const char *arg)
{
    (void)arg;
    if (control_capture_count() == 0u) {
        out("ERROR: no hay captura (provoca un evento: v, a, b o step)\r\n");
        return;
    }
    out("# evento en n=%lu, Ts=%d us\r\nn,t_us,vref_V,vout_V,d\r\n", (unsigned long)control_capture_pre(), TS_US);
    dump_next = 0u;
    dumping = true;
}

/* cal 5.991  — calibra VOUT con el multímetro (solo en lazo abierto) */
static void cmd_cal(const char *arg)
{
    float v;
    if (!require_open()) { /* cambiar la ganancia con el lazo cerrado movería la salida */
        return;
    }
    if (!parse_float(arg, 1.0f, 9.0f, &v) || !control_calibrate_vout(v)) {
        out("ERROR: cal <V del multimetro>, VOUT > 1 V y correccion <= 5 %%\r\n");
        return;
    }
    out("OK: cal = %lu ppm\r\n", (unsigned long)(control_vout_cal() * 1e6f + 0.5f));
}

/* vmin 0|1  — activa o desactiva la protección de VIN baja (0 solo sin potencia) */
static void cmd_vmin(const char *arg)
{
    bool on;
    if (!parse_bit(arg, &on)) {
        out("ERROR: vmin 0|1\r\n");
        return;
    }
    control_set_vin_low_guard(on);
    out(on ? "OK: proteccion VIN baja activa\r\n" : "OK: proteccion VIN baja DESACTIVADA (solo sin potencia)\r\n");
}

/* ============================================================================
 * 6. TABLA DE COMANDOS E INTÉRPRETE
 * ========================================================================== */

typedef struct {
    const char *name;
    void (*fn)(const char *arg);
} command_t;

static const command_t COMMANDS[] = {
    {"h", cmd_help},     {"?", cmd_help},   {"s", cmd_status}, {"d", cmd_duty},    {"step", cmd_step},
    {"pi", cmd_pi},      {"v", cmd_vref},   {"x", cmd_x},      {"a", cmd_load_a},  {"b", cmd_load_b},
    {"t", cmd_trig},     {"log", cmd_log},  {"dump", cmd_dump}, {"cal", cmd_cal},  {"vmin", cmd_vmin},
};

/* Pasa la línea a minúsculas, la separa en "comando argumento" y busca el
 * comando en la tabla. */
static void execute(char *line)
{
    for (char *p = line; *p != '\0'; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    const char *cmd = strtok(line, " \t");
    const char *arg = strtok(NULL, " \t");
    if (cmd == NULL) {
        return;
    }
    for (size_t i = 0u; i < sizeof COMMANDS / sizeof COMMANDS[0]; i++) {
        if (strcmp(cmd, COMMANDS[i].name) == 0) {
            COMMANDS[i].fn(arg);
            return;
        }
    }
    out("? comando desconocido, 'h' = ayuda\r\n");
}

/* ============================================================================
 * 7. TAREAS DEL LAZO PRINCIPAL
 * ========================================================================== */

/* Junta los caracteres que llegan por la UART hasta Enter y ejecuta la línea. */
static void console_poll(void)
{
    static char line[LINE_MAX];
    static size_t len;
    int c;
    while ((c = hw_uart_getc()) >= 0) {
        if (c == '\r' || c == '\n') {
            if (len > 0u) {
                out("\r\n");
                line[len] = '\0';
                len = 0u;
                execute(line);
                if (!dumping) { /* durante un dump, dump_tick imprime el prompt después de "# fin" */
                    prompt();
                }
            }
        } else if (c == 0x08 || c == 0x7F) { /* retroceso */
            if (len > 0u) {
                len--;
                out("\b \b");
            }
        } else if (c >= 0x20 && c <= 0x7E && len < LINE_MAX - 1u) { /* carácter imprimible: eco */
            line[len++] = (char)c;
            const char ch = (char)c;
            hw_uart_write(&ch, 1u);
        }
    }
}

/* Si una protección apagó el PWM (en la interrupción), avisa por la consola y
 * deja el lazo abierto en d = 0. */
static void handle_trip(void)
{
    static const char *const REASON[] = {"", "VOUT > 8.5 V", "VIN > 13 V", "VIN < 9 V"};
    const trip_t t = control_take_trip();
    if (t == TRIP_NONE) {
        return;
    }
    duty_now = 0u;
    duty_target = 0u;
    hw_pwm_release(); /* d ya es 0: una rampa nueva empieza desde ahí */
    out("\r\n*** DISPARO (%s): PWM OFF, PI OFF ***\r\n", REASON[t]);
    prompt();
}

/* Cada 1 ms: rampa de d en lazo abierto (con el lazo cerrado, d lo escribe el PI). */
static void open_loop_tick(void)
{
    if (control_is_closed()) {
        return;
    }
    if (duty_now < duty_target) {
        const uint32_t up = duty_now + RAMP_COUNTS_PER_MS;
        duty_now = (up > duty_target) ? duty_target : up;
    } else if (duty_now > duty_target) {
        duty_now = (duty_now - duty_target > RAMP_COUNTS_PER_MS) ? duty_now - RAMP_COUNTS_PER_MS : duty_target;
    }
    hw_pwm_set_counts(duty_now);
}

/* 'log': una fila CSV cada log_period_ms. */
static void log_tick(uint32_t now)
{
    if (dumping || log_period_ms == 0u || (now - log_last_ms) < log_period_ms) {
        return;
    }
    log_last_ms = now;
    char d[12];
    out("%lu,%lu,%s,%lu,%lu\r\n", (unsigned long)now, (unsigned long)to_mv(control_vref_now()),
        duty_str(control_duty_counts(), d, sizeof d), (unsigned long)to_mv(control_vin_v()),
        (unsigned long)to_mv(control_vout_v()));
}

/* 'dump': una fila de la captura por vuelta del lazo principal, para que el
 * watchdog y la consola sigan atendidos mientras se imprimen 2000 filas. */
static void dump_tick(void)
{
    if (!dumping) {
        return;
    }
    if (dump_next >= control_capture_count()) {
        dumping = false;
        out("# fin\r\n");
        prompt();
        return;
    }
    const capture_sample_t s = control_capture_sample(dump_next);
    const long t_us = ((long)dump_next - (long)control_capture_pre()) * TS_US;
    char a[12];
    char b[12];
    char c[12];
    out("%lu,%ld,%s,%s,%s\r\n", (unsigned long)dump_next, t_us, mv_str(s.vref_mv, a, sizeof a),
        mv_str(s.vout_mv, b, sizeof b), duty_str(s.ccr, c, sizeof c));
    dump_next++;
}

/* ============================================================================
 * 8. main(): ARRANQUE Y LAZO INFINITO
 * ========================================================================== */
int main(void)
{
    /* Arranque: hardware en estado seguro -> factores del ADC -> desde aquí la
     * interrupción del ADC llama a control_on_sample() cada 50 us. */
    hw_init();
    control_init(hw_vdda_mv());
    hw_start_sampling(control_on_sample);

    out("\r\n\r\nBuck Rev C fw %s | SYSCLK %lu MHz | PWM %lu Hz | d max 0.85 | PI Kp 0.030477 KiTs 0.0045716\r\n",
        FW_VERSION, (unsigned long)(hw_sysclk_hz() / 1000000u),
        (unsigned long)(hw_sysclk_hz() / PWM_PERIOD_COUNTS));
    if (hw_reset_was_watchdog()) {
        out("AVISO: reinicio por watchdog\r\n");
    }
    out("PWM OFF, PI OFF, cargas OFF, TRIG 0. 'h' = ayuda\r\n");
    prompt();

    /* Lazo principal: nunca se bloquea. El control NO corre aquí, sino en la
     * interrupción del ADC; esto solo atiende la consola y las tareas lentas. */
    uint32_t last_ms = hw_millis();
    for (;;) {
        hw_wdg_kick();   /* si esta línea deja de ejecutarse, el watchdog reinicia en 0.5 s */
        handle_trip();
        console_poll();
        if (!dumping && control_capture_poll()) { /* no se toca snap[] mientras se imprime */
            out("\r\n[captura lista: %lu muestras, 'dump']\r\n", (unsigned long)control_capture_count());
            prompt();
        }
        dump_tick();
        const uint32_t now = hw_millis();
        if (now != last_ms) { /* tareas de cada milisegundo */
            last_ms = now;
            open_loop_tick();
            log_tick(now);
        }
    }
}
