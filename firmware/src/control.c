/* =============================================================================
 * control.c — PI de la Entrega 3, protecciones y registro de eventos
 * =============================================================================
 *
 * LEY DE CONTROL (idéntica a la del informe de la E3, sección "Implementación
 * en el microcontrolador", y a la simulación analisis/entrega-3/matlab/e3_sim.m):
 *
 *     e[k]   = vref[k] - vout[k]                 error en voltios
 *     I[k]   = I[k-1] + KiTs · e[k]              integral (Euler hacia atrás)
 *     d[k+1] = sat_[0, 0.85]( Kp · e[k] + I[k] ) ciclo de trabajo del periodo siguiente
 *
 *     Kp   = 0.030477  (1/V)
 *     KiTs = 0.0045716 = Ki · Ts = 91.43 1/s × 50 us
 *     Ki / Kp = 3000 rad/s = 3·wc  -> el cero del PI está en 3 veces el cruce
 *
 *   Anti-windup condicional: si la salida u se sale de [0, 0.85] y el error
 *   la empuja todavía más afuera, la integral NO se actualiza.
 *
 * LÍNEA DE TIEMPO DE UN PERIODO (Ts = 50 us, ver hw.c):
 *
 *   t = 0      TIM1 reinicia su cuenta -> por hardware arranca el ADC (VOUT, VIN)
 *   t ≈ 10 us  termina la conversión -> interrupción -> control_on_sample()
 *              calcula d y lo escribe en CCR1 (registro con precarga)
 *   t = 50 us  TIM1 reinicia: recién aquí se aplica el d nuevo
 *
 *   El d calculado con la muestra k se aplica en el periodo k+1. Ese periodo de
 *   retardo, más medio periodo equivalente de la retención del PWM, es el
 *   retardo de 1.5·Ts que se incluyó en el diseño de la E3.
 *
 * CONTENIDO DEL ARCHIVO
 *   1. Constantes
 *   2. Estado (variables compartidas entre la interrupción y main)
 *   3. Funciones auxiliares
 *   4. Protecciones (detect_trip)
 *   5. EL PI (pi_update)                           <- lo más importante
 *   6. Registro de eventos (capture_record)
 *   7. La interrupción de cada periodo (control_on_sample)
 *   8. Funciones que usa la consola (arrancar/parar el PI, referencia, calibración…)
 *   9. Entrega de la captura a main (control_capture_poll)
 */
#include "control.h"

#include "hw.h"

/* ============================================================================
 * 1. CONSTANTES
 * ========================================================================== */

/* Ganancias del PI (diseño de la Entrega 3, sin reajustes). */
#define KP              0.030477f
#define KI_TS           0.0045716f /* Ki = 91.43 1/s por Ts = 50 us */

#define PERIOD_F        ((float)PWM_PERIOD_COUNTS)             /* 4000 */
#define DUTY_MAX        ((float)PWM_MAX_COUNTS / PERIOD_F)     /* 3400 / 4000 = 0.85 */
#define VREF_RAMP_V     0.0025f    /* por muestra: 0.0025 V × 20 000 muestras/s = 0.05 V/ms */

/* Protecciones: se disparan si la condición dura TRIP_SAMPLES muestras seguidas. */
#define VOUT_TRIP_V     8.5f
#define VIN_HIGH_TRIP_V 13.0f      /* VIN_SENSE se satura cerca de 13.2 V */
#define VIN_LOW_TRIP_V  9.0f
#define VIN_START_MIN_V 10.5f      /* 'pi on' exige al menos esta VIN */
#define TRIP_SAMPLES    60u        /* 60 × 50 us = 3 ms */

/* Medición. */
#define EMA_ALPHA       (1.0f / 256.0f) /* filtro de la consola: 256 × 50 us ≈ 13 ms */
#define ADC_FULL_SCALE  4095.0f         /* ADC de 12 bits */
#define DIVIDER_INV     4.0f            /* divisores 30 k / 10 k: VOUT = V_pin × 4 */
#define CAL_MIN         0.95f           /* 'cal' acepta correcciones de ±5 % como máximo */
#define CAL_MAX         1.05f

/* ============================================================================
 * 2. ESTADO
 *    "volatile" = la variable la cambia la interrupción o main y el compilador
 *    no puede suponer que no cambió entre dos lecturas.
 * ========================================================================== */

/* Estado del lazo: lo escribe la interrupción, o main con interrupciones bloqueadas. */
static volatile bool closed;              /* true = PI activo (lazo cerrado) */
static volatile bool start_req;           /* main pidió arrancar el PI; lo hace la interrupción */
static volatile float vref_target = 6.0f; /* referencia final pedida */
static volatile float vref_now;           /* referencia que ve el PI ahora (sube en rampa) */
static float integ;                       /* I[k], el estado del integrador (en unidades de d) */

/* Mediciones. */
static uint32_t vdda;                     /* referencia del ADC, mV */
static volatile float vout_cal = 1.0f;    /* corrección de ganancia de VOUT ('cal') */
static volatile float vout_scale;         /* V por cuenta del ADC, ya con la calibración */
static float vin_scale;
static volatile float vout_ema;           /* VOUT filtrada (solo consola y 'cal') */
static volatile float vin_ema;
static bool ema_ready;
static volatile uint32_t sample_count;

/* Protecciones. */
static volatile bool vin_low_guard = true; /* 'vmin 0' la desactiva (pruebas sin potencia) */
static volatile trip_t trip;               /* último disparo, lo lee main */
static uint32_t n_vout_high;               /* muestras seguidas fuera de límite */
static uint32_t n_vin_high;
static uint32_t n_vin_low;

/* Registro de eventos: la interrupción llena ring[] (buffer circular) y main
 * copia una captura terminada en snap[], que es lo que imprime 'dump'. */
static capture_sample_t ring[CAPTURE_LEN];
static capture_sample_t snap[CAPTURE_LEN];
static volatile uint32_t ring_head;       /* próxima posición a escribir */
static volatile uint32_t ring_fill;       /* cuántas muestras válidas hay */
static volatile uint32_t post_left;       /* muestras que faltan después del evento */
static volatile uint32_t trig_index;      /* posición del evento en ring[] */
static volatile uint32_t trig_pre;        /* muestras previas disponibles */
static volatile bool event_req;           /* main pidió marcar un evento */
static volatile bool ring_frozen;         /* captura completa, esperando que main la copie */
static uint32_t snap_count;
static uint32_t snap_pre;

/* ============================================================================
 * 3. FUNCIONES AUXILIARES
 * ========================================================================== */

/* Satura x al intervalo [lo, hi]. */
static float clampf(float x, float lo, float hi) { return (x < lo) ? lo : ((x > hi) ? hi : x); }

/* Voltios -> milivoltios en 16 bits (saturado) para el registro. */
static uint16_t to_u16_milli(float v)
{
    const float mv = v * 1000.0f + 0.5f;
    return (mv <= 0.0f) ? 0u : ((mv >= 65535.0f) ? 65535u : (uint16_t)mv);
}

/* Factor de conversión del ADC: V = cuentas × VDDA / 4095 × 4.
 * Con VDDA ≈ 3.3 V, 1 cuenta ≈ 3.2 mV en VOUT. */
void control_init(uint32_t vdda_mv)
{
    vdda = vdda_mv;
    vin_scale = (float)vdda_mv * 0.001f * DIVIDER_INV / ADC_FULL_SCALE;
    vout_scale = vin_scale * vout_cal;
}

/* Contador de muestras seguidas: suma 1 si se cumple la condición, si no vuelve a 0. */
static uint32_t count_if(bool cond, uint32_t n) { return cond ? n + 1u : 0u; }

/* ============================================================================
 * 4. PROTECCIONES
 *    Apagan el PWM si VOUT > 8.5 V, VIN > 13 V o VIN < 9 V durante 3 ms
 *    seguidos (60 muestras). Exigir 3 ms evita disparos por ruido.
 * ========================================================================== */

/* Devuelve el motivo del disparo cuando un límite se mantuvo TRIP_SAMPLES muestras. */
static trip_t detect_trip(float vout, float vin, bool active)
{
    if (!active) { /* con el PWM apagado no hay nada que proteger */
        n_vout_high = n_vin_high = n_vin_low = 0u;
        return TRIP_NONE;
    }
    n_vout_high = count_if(vout > VOUT_TRIP_V, n_vout_high);
    n_vin_high = count_if(vin > VIN_HIGH_TRIP_V, n_vin_high);
    n_vin_low = count_if(vin_low_guard && vin < VIN_LOW_TRIP_V, n_vin_low);
    if (n_vout_high >= TRIP_SAMPLES) {
        return TRIP_VOUT_HIGH;
    }
    if (n_vin_high >= TRIP_SAMPLES) {
        return TRIP_VIN_HIGH;
    }
    return (n_vin_low >= TRIP_SAMPLES) ? TRIP_VIN_LOW : TRIP_NONE;
}

/* ============================================================================
 * 5. EL PI  —  se ejecuta una vez por periodo (20 kHz) dentro de la interrupción
 *    Entrada: vout medida (V). Salida: nuevo CCR1 en cuentas (d × 4000).
 * ========================================================================== */
static uint32_t pi_update(float vout)
{
    /* (a) Rampa de referencia: vref_now se acerca a vref_target como máximo
     *     0.0025 V por muestra (0.05 V/ms). Se usa en el arranque suave. En los
     *     escalones de los ensayos, control_vref_step() pone vref_now =
     *     vref_target de una vez, así que aquí no hay rampa: es un escalón real. */
    const float target = vref_target;
    float ref = vref_now;
    if (ref < target) {
        ref = (target - ref > VREF_RAMP_V) ? ref + VREF_RAMP_V : target;
    } else if (ref > target) {
        ref = (ref - target > VREF_RAMP_V) ? ref - VREF_RAMP_V : target;
    }
    vref_now = ref;

    /* (b) Ley PI:  e = vref - vout;  I_nuevo = I + KiTs·e;  u = Kp·e + I_nuevo */
    const float e = ref - vout;
    float i_new = integ + KI_TS * e;
    float u = KP * e + i_new;

    /* (c) Anti-windup condicional: si u se pasa de 0.85 y el error pide MÁS d
     *     (e > 0), o si u es negativa y el error pide MENOS d (e < 0), no se
     *     integra: se conserva la integral anterior. Así la integral no se
     *     "infla" mientras el actuador está saturado. */
    if ((u > DUTY_MAX && e > 0.0f) || (u < 0.0f && e < 0.0f)) {
        i_new = integ;
        u = KP * e + integ;
    }

    /* (d) Saturación a [0, 0.85] de la integral y de la salida, y paso a
     *     cuentas del timer (redondeado): CCR1 = d × 4000. */
    integ = clampf(i_new, 0.0f, DUTY_MAX);
    u = clampf(u, 0.0f, DUTY_MAX);
    return (uint32_t)(u * PERIOD_F + 0.5f);
}

/* ============================================================================
 * 6. REGISTRO DE EVENTOS
 *    Siempre se guardan las últimas muestras en un buffer circular. Cuando main
 *    marca un evento (comandos v, a, b, step, pi on), se guardan 200 muestras
 *    previas (10 ms) y 1800 posteriores (90 ms) y el buffer se congela hasta
 *    que main lo copia. Es lo que se descarga con 'dump' (archivos *_fw.csv).
 * ========================================================================== */
static void capture_record(float vout, uint32_t ccr)
{
    if (ring_frozen) {
        event_req = false; /* se descarta: un disparo tardío etiquetaría mal la captura */
        return;
    }
    const uint32_t head = ring_head;
    ring[head].vref_mv = closed ? to_u16_milli(vref_now) : 0u;
    ring[head].vout_mv = to_u16_milli(vout);
    ring[head].ccr = (uint16_t)ccr;
    if (event_req) {
        event_req = false;
        if (post_left == 0u) { /* se ignoran eventos mientras hay una captura en curso */
            trig_index = head;
            trig_pre = (ring_fill < CAPTURE_PRE) ? ring_fill : CAPTURE_PRE;
            post_left = CAPTURE_LEN - CAPTURE_PRE;
        }
    }
    ring_head = (head + 1u) % CAPTURE_LEN;
    if (ring_fill < CAPTURE_LEN) {
        ring_fill++;
    }
    if (post_left > 0u && --post_left == 0u) {
        ring_frozen = true;
    }
}

/* ============================================================================
 * 7. LA INTERRUPCIÓN DE CADA PERIODO
 *    La llama ADC1_IRQHandler (hw.c) cada 50 us con las lecturas crudas.
 *    Orden: convertir a voltios -> filtrar para la consola -> protecciones ->
 *    arranque sin salto (si se pidió) -> PI -> registrar la muestra.
 * ========================================================================== */
void control_on_sample(uint16_t vout_raw, uint16_t vin_raw)
{
    sample_count++;

    /* Cuentas del ADC -> voltios en el nodo real (×4 del divisor, con calibración).
     * El PI usa esta lectura SIN filtrar; el filtro EMA es solo para mostrar. */
    const float vout = (float)vout_raw * vout_scale;
    const float vin = (float)vin_raw * vin_scale;
    if (!ema_ready) {
        vout_ema = vout;
        vin_ema = vin;
        ema_ready = true;
    }
    vout_ema += (vout - vout_ema) * EMA_ALPHA;
    vin_ema += (vin - vin_ema) * EMA_ALPHA;

    uint32_t ccr = hw_pwm_counts();
    /* Las protecciones solo vigilan si hay algo encendido (PI activo o d > 0). */
    const trip_t t = detect_trip(vout, vin, closed || start_req || ccr > 0u);
    if (t != TRIP_NONE) {
        /* Disparo: PWM en bajo de inmediato y PI apagado. */
        hw_pwm_trip();
        closed = false;
        start_req = false;
        trip = t;
        ccr = 0u;
    } else if (start_req) {
        /* Arranque SIN SALTO ("bumpless"): la integral toma el d que ya había en
         * lazo abierto y la referencia arranca en la VOUT medida. Así e = 0 en
         * la primera muestra y d no salta; luego vref sube en rampa a 6 V. */
        start_req = false;
        integ = (float)ccr / PERIOD_F;
        vref_now = vout;
        closed = true;
    }
    if (closed) {
        ccr = pi_update(vout);  /* calcula d[k+1] */
        hw_pwm_set_counts(ccr); /* se aplica en el próximo periodo (precarga) */
    }
    capture_record(vout, ccr);
}

/* ============================================================================
 * 8. FUNCIONES QUE USA LA CONSOLA (main.c)
 *    Las que cambian varias variables del lazo bloquean las interrupciones un
 *    instante (hw_irq_lock) para que la interrupción no vea un estado a medias.
 * ========================================================================== */

bool control_is_closed(void) { return closed; }

/* 'pi on': no cierra el lazo directamente, solo lo pide (start_req). El cierre
 * real lo hace la interrupción en la próxima muestra (sección 7). */
bool control_pi_start(float vref_target_v)
{
    if (vin_low_guard && vin_ema < VIN_START_MIN_V) {
        return false; /* sin fuente de 12 V no se arranca */
    }
    const uint32_t key = hw_irq_lock();
    vref_target = vref_target_v;
    if (!closed) {
        start_req = true;
    }
    hw_irq_unlock(key);
    return true;
}

/* 'pi off': abre el lazo y devuelve el d actual, que queda fijo en lazo abierto. */
uint32_t control_pi_stop(void)
{
    const uint32_t key = hw_irq_lock();
    closed = false;
    start_req = false;
    const uint32_t ccr = hw_pwm_counts();
    hw_irq_unlock(key);
    return ccr;
}

void control_force_open(void) { (void)control_pi_stop(); }

/* Comando 'v 7' con el PI activo: ESCALÓN de referencia (sin rampa) de hasta
 * 1.5 V. Pone vref_target y vref_now al mismo valor y marca el evento para
 * que quede registrado. Es lo que se usa en los ensayos 6→7 V y 6→5 V. */
bool control_vref_step(float vref_v)
{
    const uint32_t key = hw_irq_lock();
    const float delta = vref_v - vref_now;
    const bool ok = closed && delta <= CONTROL_VREF_STEP_MAX_V && delta >= -CONTROL_VREF_STEP_MAX_V;
    if (ok) {
        vref_target = vref_v;
        vref_now = vref_v;
        event_req = true;
    }
    hw_irq_unlock(key);
    return ok;
}

/* Lecturas simples para la consola ('s', 'log'). */
void control_set_vref_target(float vref_v) { vref_target = vref_v; }
float control_vref_target(void) { return vref_target; }
float control_vref_now(void) { return closed ? vref_now : 0.0f; }
uint32_t control_duty_counts(void) { return hw_pwm_counts(); }
uint32_t control_sample_count(void) { return sample_count; }
float control_vout_v(void) { return vout_ema; }
float control_vin_v(void) { return vin_ema; }
uint32_t control_vdda_mv(void) { return vdda; }
float control_vout_cal(void) { return vout_cal; }

/* 'cal 5.991': corrige la ganancia de VOUT para que el ADC coincida con el
 * multímetro. Nuevo factor = factor actual × (multímetro / lectura del ADC).
 * En la E4: 5.991 / 6.000 -> -0.15 %. Vive en RAM: se pierde al reiniciar. */
bool control_calibrate_vout(float measured_v)
{
    const float reading = vout_ema;
    if (reading < 1.0f || measured_v < 1.0f) {
        return false;
    }
    const float cal = vout_cal * measured_v / reading;
    if (cal < CAL_MIN || cal > CAL_MAX) {
        return false; /* una corrección mayor a 5 % indica un error de medida */
    }
    vout_cal = cal;
    vout_scale = vin_scale * cal;
    vout_ema = measured_v;
    return true;
}

void control_set_vin_low_guard(bool on) { vin_low_guard = on; }
bool control_vin_low_guard(void) { return vin_low_guard; }

/* main pregunta si hubo un disparo; se devuelve y se borra en un solo paso. */
trip_t control_take_trip(void)
{
    const uint32_t key = hw_irq_lock();
    const trip_t t = trip;
    trip = TRIP_NONE;
    hw_irq_unlock(key);
    return t;
}

/* Pide marcar un evento; la interrupción lo atiende en la próxima muestra. */
void control_mark_event(void) { event_req = true; }

/* ============================================================================
 * 9. ENTREGA DE LA CAPTURA A MAIN
 * ========================================================================== */

/* Si hay una captura completa, la copia en orden (de la más vieja a la más
 * nueva) de ring[] a snap[] y libera el buffer circular. */
bool control_capture_poll(void)
{
    if (!ring_frozen) {
        return false;
    }
    /* Con el buffer congelado la interrupción no escribe: se "endereza" el
     * buffer circular (muestras previas + posteriores) en snap[]. */
    const uint32_t pre = trig_pre;
    const uint32_t count = pre + (CAPTURE_LEN - CAPTURE_PRE);
    const uint32_t start = (trig_index + CAPTURE_LEN - pre) % CAPTURE_LEN;
    for (uint32_t i = 0u; i < count; i++) {
        snap[i] = ring[(start + i) % CAPTURE_LEN];
    }
    snap_count = count;
    snap_pre = pre;
    ring_fill = 0u; /* las muestras previas del próximo evento deben ser más nuevas que esta captura */
    ring_frozen = false;
    return true;
}

uint32_t control_capture_count(void) { return snap_count; }
uint32_t control_capture_pre(void) { return snap_pre; }
capture_sample_t control_capture_sample(uint32_t i) { return snap[(i < snap_count) ? i : 0u]; }
