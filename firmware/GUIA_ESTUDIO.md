# Guía de estudio del firmware (sustentación de la Entrega 4)

El código de `src/` está comentado en español y agrupado por secciones numeradas.
**Compila al mismo binario, byte por byte, que el que se cargó en la NUCLEO para los
ensayos** (sha256 de `firmware.bin`: `5a098e37…f418bd`, igual al del commit
`2a6e74d`). Los comentarios cambiaron; el comportamiento no.

## Orden de lectura (≈ 30 min)

| # | Dónde | Qué entender |
|---|---|---|
| 1 | `src/main.c`, comentario inicial | Los dos "hilos": la interrupción del ADC (control, 20 kHz) y el lazo principal (consola) |
| 2 | `src/control.c`, comentario inicial | La ley PI y la línea de tiempo de un periodo (de dónde sale el retardo de 1.5 Ts) |
| 3 | `src/control.c`, sección 5 `pi_update` | **El PI línea por línea**: rampa de referencia, ley PI, anti-windup, saturación |
| 4 | `src/control.c`, sección 7 `control_on_sample` | Qué pasa en cada muestra: voltios, protecciones, arranque sin salto, PI, registro |
| 5 | `src/hw.c`, sección 5 `pwm_init` | ARR = 3999 → 20 kHz, precarga de CCR1, TRGO que dispara el ADC |
| 6 | `src/hw.c`, sección 6 `adc_init` / `hw_start_sampling` | Grupo inyectado VOUT + VIN disparado por TIM1; por qué `ScanConvMode` debe ser ENABLE |
| 7 | `src/main.c`, sección 5 | Los comandos de la demo: `pi on`, `v 7`, `a 0`, `b 1`, `cal`, `x` |

Lo demás (consola, `log`, `dump`, buffer circular) es infraestructura de medición:
basta saber para qué sirve.

## Preguntas probables

| Pregunta | Respuesta corta | Dónde está |
|---|---|---|
| ¿Cómo discretizaron el PI? | Euler hacia atrás: `I += KiTs·e`, con KiTs = Ki·Ts = 91.43 × 50 µs | `control.c`, `pi_update` |
| ¿Por qué Ki/Kp = 3000? | El cero del PI está en 3·ωc (ωc = 1000 rad/s), diseño de la E3 | `control.c`, comentario inicial |
| ¿Cómo sale 20 kHz? | 80 MHz / (3999 + 1) = 20 kHz; d = CCR1/4000 | `hw.c`, `pwm_init` |
| ¿Dónde está el retardo de 1.5 Ts? | d se calcula con la muestra k y se aplica en el periodo k+1 (1 Ts), más ½ Ts de la retención del PWM | `control.c`, comentario inicial |
| ¿Por qué muestrear al inicio del periodo? | Siempre el mismo punto del rizado: no hay aliasing | `hw.c`, sección 5 |
| ¿Cómo pasan de cuentas a voltios? | cuentas × VDDA/4095 × 4 (divisor 30k/10k), con la calibración del multímetro | `control.c`, `control_init` |
| ¿Qué es el anti-windup? | Si d está saturado y el error empuja más afuera, no se integra | `control.c`, `pi_update` (c) |
| ¿Por qué d ≤ 0.85? | Cerca de 1 el bootstrap se descarga y Q1 entra en zona lineal. Hay dos barreras: el PI y `hw_pwm_set_counts` | `hw.h`, `hw.c` |
| ¿Cómo evitan el salto al cerrar el lazo? | La integral arranca con el d vigente y vref con la VOUT medida (e = 0); luego vref sube a 0.05 V/ms | `control.c`, sección 7 |
| ¿Qué protecciones hay? | VOUT > 8.5 V, VIN > 13 V o VIN < 9 V durante 3 ms → PWM en bajo ya. Watchdog de 0.5 s | `control.c`, sección 4 |
| ¿Qué pasa si el micro se cuelga o se reinicia? | El watchdog lo reinicia; PA8 queda como entrada y R2 apaga Q1 por hardware | `hw.c`, comentario inicial |
| ¿Por qué el PI va en una interrupción y no en `main`? | Período fijo de 50 µs sin importar lo que haga la consola; prioridad máxima | `main.c`, comentario inicial |
| ¿Cuánto tarda la interrupción? | Se estima en menos de 10 µs de los 50 µs (FPU por hardware, `fpu.py`) | informe E4 |
| ¿Por qué el PWM medido fue 19.84 kHz? | El oscilador interno MSI tiene ~1 % de tolerancia; Ki efectivo cambia 0.8 %, despreciable | `hw.c`, sección 3 |
| ¿Cómo se sincronizan osciloscopio y firmware? | Cada evento invierte TRIG (TP10) y pide una captura: t = 0 común | `main.c`, `mark_event` |

## Comprobar que el binario es el mismo

```sh
cd firmware && pio run -t clean && pio run
sha256sum .pio/build/nucleo_l432kc/firmware.bin   # 5a098e375a11553878c38ab5b8b65510f1334c8ca1bdd6cb5df51ab3e1f418bd
```
