/* =============================================================================
 * control.h — Lazo de control del Buck Rev C
 * =============================================================================
 *
 * Qué hace este módulo (control.c):
 *   1. El PI de la Entrega 3: Kp, KiTs, anti-windup y límite d <= 0.85.
 *   2. Las protecciones: VOUT alta, VIN alta y VIN baja.
 *   3. Las mediciones filtradas que muestra la consola (VOUT y VIN).
 *   4. El registro de cada evento (2000 muestras), que se descarga con 'dump'.
 *
 * Quién llama a qué:
 *   - control_on_sample() la llama la interrupción del ADC una vez por periodo
 *     de PWM (20 kHz, cada 50 us). Es el corazón del controlador.
 *   - Todas las demás funciones las llama el lazo principal (main.c) cuando
 *     llega un comando por la consola serie.
 */
#ifndef CONTROL_H
#define CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#define CONTROL_VREF_MIN_V      3.0f  /* rango aceptado por el comando 'v' */
#define CONTROL_VREF_MAX_V      7.5f
#define CONTROL_VREF_STEP_MAX_V 1.5f  /* escalón de referencia más grande permitido */
#define CAPTURE_LEN             2000u /* muestras por captura, una por periodo PWM (100 ms) */
#define CAPTURE_PRE             200u  /* muestras guardadas ANTES del evento (10 ms) */

/* Motivo por el que una protección apagó el PWM. */
typedef enum { TRIP_NONE = 0, TRIP_VOUT_HIGH, TRIP_VIN_HIGH, TRIP_VIN_LOW } trip_t;

/* Una fila del registro de eventos (se guarda en enteros para ahorrar RAM). */
typedef struct {
    uint16_t vref_mv;
    uint16_t vout_mv;
    uint16_t ccr; /* ciclo de trabajo × PWM_PERIOD_COUNTS */
} capture_sample_t;

/* ---- Lo que corre en la interrupción del ADC (20 kHz) -------------------- */

void control_init(uint32_t vdda_mv);
void control_on_sample(uint16_t vout_raw, uint16_t vin_raw);

/* ---- Encender, apagar y mover el PI (desde la consola) ------------------- */

bool control_is_closed(void);
/* Arranque sin salto: la integral toma el d vigente y vref sube en rampa desde
 * la VOUT medida hasta vref_target a 0.05 V/ms. Devuelve false si VIN es muy
 * baja (protección activa). */
bool control_pi_start(float vref_target_v);
/* Sale del lazo cerrado; devuelve el d (en cuentas) que queda en lazo abierto. */
uint32_t control_pi_stop(void);
void control_force_open(void);
/* Lazo cerrado: escalón inmediato de referencia (|escalón| <= 1.5 V); marca un evento. */
bool control_vref_step(float vref_v);
void control_set_vref_target(float vref_v); /* lo usa el próximo 'pi on' */
float control_vref_target(void);
float control_vref_now(void);
uint32_t control_duty_counts(void);
uint32_t control_sample_count(void); /* interrupciones del ADC desde el arranque */

/* ---- Mediciones, calibración y protecciones ------------------------------ */

float control_vout_v(void); /* filtrada, tau ≈ 13 ms (solo para mostrar) */
float control_vin_v(void);
uint32_t control_vdda_mv(void);
float control_vout_cal(void);
bool control_calibrate_vout(float measured_v);
void control_set_vin_low_guard(bool on);
bool control_vin_low_guard(void);
trip_t control_take_trip(void); /* devuelve y borra el último disparo */

/* ---- Registro de eventos (comando 'dump') -------------------------------- */

void control_mark_event(void);
bool control_capture_poll(void); /* true una sola vez cuando hay una captura nueva */
uint32_t control_capture_count(void);
uint32_t control_capture_pre(void);
capture_sample_t control_capture_sample(uint32_t i);

#endif /* CONTROL_H */
