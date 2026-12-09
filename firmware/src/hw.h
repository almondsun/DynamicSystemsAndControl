/* =============================================================================
 * hw.h — Capa de hardware de la NUCLEO-L432KC para el Buck Rev C
 * =============================================================================
 *
 * Este módulo (hw.c) es el ÚNICO que toca registros del microcontrolador.
 * control.c y main.c solo llaman a las funciones de abajo; así el PI no sabe
 * nada de timers ni de pines.
 *
 * Mapa de pines (laboratorio/guia-puesta-en-marcha.md, sección 5):
 *
 *   Pin MCU   Pin NUCLEO  Periférico  Señal en la placa
 *   -------   ----------  ----------  -----------------------------------------
 *   PA8       D9          TIM1_CH1    PWM, activo en alto: alto = Q1 encendido
 *   PA12      D2          GPIO        LSW_A, 1 = carga de 36 Ω conectada (J3)
 *   PB0       D3          GPIO        LSW_B, 1 = carga de 24 Ω conectada (J4)
 *   PA4       A3          GPIO        TRIG, marca de eventos para el osciloscopio (TP10)
 *   PA1       A1          ADC1_IN6    VOUT_SENSE = VOUT × 0.25 (divisor 30 k / 10 k)
 *   PA3       A2          ADC1_IN8    VIN_SENSE  = VIN  × 0.25
 *   PA2/PA15  —           USART2      Puerto COM virtual del ST-LINK, 115200 8N1
 *
 * Muestreo (la clave del control digital):
 *   El evento de actualización de TIM1 (inicio de cada periodo de PWM) dispara
 *   POR HARDWARE el grupo "inyectado" del ADC, que convierte VOUT y luego VIN.
 *   Al terminar, la interrupción del ADC llama a la función de muestra
 *   (control_on_sample), que puede escribir el nuevo ciclo de trabajo. CCR1
 *   tiene precarga, así que el valor nuevo se aplica en el periodo siguiente.
 */
#ifndef HW_H
#define HW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Periodo del PWM en cuentas del timer: 80 MHz / 4000 = 20 kHz (ARR = 3999).
 * El ciclo de trabajo es d = CCR1 / 4000. */
#define PWM_PERIOD_COUNTS 4000u
/* Límite duro del ciclo de trabajo: 3400 / 4000 = 0.85. Con d cercano a 1 el
 * condensador de bootstrap se descarga y Q1 entra en zona lineal. */
#define PWM_MAX_COUNTS    3400u

typedef enum { LOAD_SW_A, LOAD_SW_B } load_sw_t; /* A = 36 Ω (J3), B = 24 Ω (J4) */

/* Tipo de la función que se ejecuta en cada muestra del ADC (VOUT y VIN crudos). */
typedef void (*hw_sample_cb_t)(uint16_t vout_raw, uint16_t vin_raw);

/* ---- Arranque ------------------------------------------------------------ */

/* Deja todo en estado seguro: PWM en bajo, cargas apagadas, TRIG en bajo, VDDA
 * medido y watchdog de 0.5 s corriendo. Todavía no arranca el muestreo. */
void hw_init(void);
/* Arranca el muestreo disparado por TIM1; cb corre dentro de la interrupción del ADC. */
void hw_start_sampling(hw_sample_cb_t cb);
bool hw_reset_was_watchdog(void); /* ¿el último reinicio lo causó el watchdog? */
uint32_t hw_sysclk_hz(void);
uint32_t hw_vdda_mv(void);        /* tensión de referencia del ADC medida al arrancar */

/* ---- PWM ----------------------------------------------------------------- */

/* Escribe CCR1 (recortado a PWM_MAX_COUNTS). Se ignora si el PWM está disparado
 * por una protección. */
void hw_pwm_set_counts(uint32_t counts);
uint32_t hw_pwm_counts(void);
/* Apagado inmediato: la salida baja ya, sin esperar el fin del periodo. */
void hw_pwm_off(void);
/* Apagado inmediato que además bloquea hw_pwm_set_counts hasta hw_pwm_release(). */
void hw_pwm_trip(void);
void hw_pwm_release(void);

/* ---- Cargas conmutables y marca TRIG ------------------------------------- */

void hw_load_set(load_sw_t sw, bool on);
bool hw_load_get(load_sw_t sw);
void hw_trig_set(bool on);
bool hw_trig_get(void);

/* ---- Consola serie ------------------------------------------------------- */

int hw_uart_getc(void); /* -1 si no hay ningún carácter esperando */
void hw_uart_write(const char *s, size_t n);

/* ---- Utilidades ---------------------------------------------------------- */

uint32_t hw_irq_lock(void);          /* deshabilita interrupciones; devuelve el PRIMASK previo */
void hw_irq_unlock(uint32_t primask);
void hw_wdg_kick(void);              /* "alimenta" el watchdog */
uint32_t hw_millis(void);            /* milisegundos desde el arranque */

#endif /* HW_H */
