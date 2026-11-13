/*
 * This program is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 */

// Electrostatic capacitive (EC) matrix scanning for AT32F405.
//
// Circuit (one sense amplifier for the whole matrix):
//   row GPIO -> series resistor -> key electrode (row side)
//   key electrode (column side) -> 4051 channel (with pull-down)
//   4051 common -> sense node (capacitor to GND, discharge GPIO)
//   sense node -> non-inverting amplifier -> ADC input
//
// Per key: select the column on the multiplexer, discharge the sense node,
// release it, step the row high and sample the amplifier output while the
// charge injected through the key capacitance is held on the sense node.
// A pressed key couples more charge, so the value rises with travel.
//
// The scan is blocking and runs in `analog_task()`. Interrupts are masked only
// between releasing the sense node and the end of the conversion (a few
// microseconds) so the sample timing does not depend on USB activity.

#include "hardware/hardware.h"

#include "at32f402_405.h"

#if !defined(ANALOG_EC)
#error "analog_ec.c is only built for keyboards with analog.type = \"ec\""
#endif

#if defined(SPLIT_KEYBOARD)
#error "The EC analog driver does not support split keyboards yet"
#endif

#if !defined(EC_ADC_SAMPLE_CYCLES)
// The amplifier output is low impedance, so a short sample time is enough.
#define EC_ADC_SAMPLE_CYCLES ADC_SAMPLETIME_7_5
#endif

// GPIO ports and pins for each ADC channel (same order as the driver metadata)
static gpio_type *const channel_ports[] = {
    GPIOA, GPIOA, GPIOA, GPIOA, GPIOA, GPIOA, GPIOA, GPIOA,
    GPIOB, GPIOB, GPIOC, GPIOC, GPIOC, GPIOC, GPIOC, GPIOC,
};
static const uint16_t channel_pins[] = {
    GPIO_PINS_0, GPIO_PINS_1, GPIO_PINS_2, GPIO_PINS_3,
    GPIO_PINS_4, GPIO_PINS_5, GPIO_PINS_6, GPIO_PINS_7,
    GPIO_PINS_0, GPIO_PINS_1, GPIO_PINS_0, GPIO_PINS_1,
    GPIO_PINS_2, GPIO_PINS_3, GPIO_PINS_4, GPIO_PINS_5,
};

_Static_assert(M_ARRAY_SIZE(channel_ports) == ADC_NUM_CHANNELS,
               "Invalid number of ADC channels");
_Static_assert(M_ARRAY_SIZE(channel_pins) == ADC_NUM_CHANNELS,
               "Invalid number of ADC channels");
_Static_assert(EC_OUTPUT_CHANNEL < ADC_NUM_CHANNELS,
               "Invalid EC output ADC channel");

static gpio_type *const row_ports[] = EC_ROW_PORTS;
static const uint16_t row_pins[] = EC_ROW_PINS;

_Static_assert(M_ARRAY_SIZE(row_ports) == EC_NUM_ROWS, "Invalid EC rows");
_Static_assert(M_ARRAY_SIZE(row_pins) == EC_NUM_ROWS, "Invalid EC rows");

static gpio_type *const mux_select_ports[] = EC_MUX_SELECT_PORTS;
static const uint16_t mux_select_pins[] = EC_MUX_SELECT_PINS;

_Static_assert(M_ARRAY_SIZE(mux_select_ports) == EC_NUM_MUX_SELECT_PINS,
               "Invalid EC multiplexer select pins");
_Static_assert(M_ARRAY_SIZE(mux_select_pins) == EC_NUM_MUX_SELECT_PINS,
               "Invalid EC multiplexer select pins");

#if EC_NUM_MUX_ENABLE > 0
// Active-low enable (INH) pin of each multiplexer
static gpio_type *const mux_enable_ports[] = EC_MUX_ENABLE_PORTS;
static const uint16_t mux_enable_pins[] = EC_MUX_ENABLE_PINS;

_Static_assert(M_ARRAY_SIZE(mux_enable_ports) == EC_NUM_MUX_ENABLE,
               "Invalid EC multiplexer enable pins");
_Static_assert(M_ARRAY_SIZE(mux_enable_pins) == EC_NUM_MUX_ENABLE,
               "Invalid EC multiplexer enable pins");
#define EC_NUM_MUXES EC_NUM_MUX_ENABLE
#else
#define EC_NUM_MUXES 1
#endif

_Static_assert(EC_NUM_COLS == (1 << EC_NUM_MUX_SELECT_PINS) * EC_NUM_MUXES,
               "EC column count must match the multiplexer channels");

// 1-based key index for each row and column (multiplexer * channels +
// channel). A value of 0 means no key is connected.
static const uint16_t ec_key_matrix[EC_NUM_ROWS][EC_NUM_COLS] = EC_KEY_MATRIX;

_Static_assert(M_ARRAY_SIZE(ec_key_matrix) == EC_NUM_ROWS,
               "Invalid EC key matrix");

// ADC values for each key
static uint16_t adc_values[NUM_KEYS];

static void ec_delay_us(uint32_t us) {
  const uint32_t start = board_cycle_count();
  const uint32_t cycles = (F_CPU / 1000000U) * us;
  while (board_cycle_count() - start < cycles)
    ;
}

static void ec_gpio_output(gpio_type *port, uint16_t pin,
                           gpio_output_type out_type, confirm_state level) {
  gpio_init_type init;

  // Latch the level first so the pin does not glitch when it becomes an output
  gpio_bits_write(port, pin, level);
  gpio_default_para_init(&init);
  init.gpio_pins = pin;
  init.gpio_mode = GPIO_MODE_OUTPUT;
  init.gpio_out_type = out_type;
  init.gpio_pull = GPIO_PULL_NONE;
  init.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
  gpio_init(port, &init);
}

static uint16_t ec_adc_convert(void) {
  adc_flag_clear(ADC1, ADC_CCE_FLAG);
  adc_ordinary_software_trigger_enable(ADC1, TRUE);
  while (adc_flag_get(ADC1, ADC_CCE_FLAG) == RESET)
    ;
  return adc_ordinary_conversion_data_get(ADC1);
}

static void ec_scan(void) {
  for (uint32_t col = 0; col < EC_NUM_COLS; col++) {
    const uint32_t channel = col & ((1U << EC_NUM_MUX_SELECT_PINS) - 1U);

    for (uint32_t i = 0; i < EC_NUM_MUX_SELECT_PINS; i++)
      gpio_bits_write(mux_select_ports[i], mux_select_pins[i],
                      (confirm_state)((channel >> i) & 1U));
#if EC_NUM_MUX_ENABLE > 0
    const uint32_t mux = col >> EC_NUM_MUX_SELECT_PINS;
    for (uint32_t i = 0; i < EC_NUM_MUX_ENABLE; i++)
      gpio_bits_write(mux_enable_ports[i], mux_enable_pins[i],
                      (confirm_state)(i != mux));
#endif

    for (uint32_t row = 0; row < EC_NUM_ROWS; row++) {
      const uint16_t key = ec_key_matrix[row][col];
      if (key == 0 || key > NUM_KEYS)
        continue;

      // Discharge the sense node; this also covers multiplexer settling
      gpio_bits_write(EC_DISCHARGE_PORT, EC_DISCHARGE_PIN, FALSE);
      ec_delay_us(EC_DISCHARGE_US);

      const uint32_t primask = __get_PRIMASK();
      __disable_irq();
      // Release the sense node (open-drain high = high impedance) and step
      // the row so the key capacitance injects charge onto the sense node
      gpio_bits_write(EC_DISCHARGE_PORT, EC_DISCHARGE_PIN, TRUE);
      gpio_bits_write(row_ports[row], row_pins[row], TRUE);
      ec_delay_us(EC_CHARGE_US);
      const uint16_t value = ec_adc_convert();
      gpio_bits_write(row_ports[row], row_pins[row], FALSE);
      __set_PRIMASK(primask);

      adc_values[key - 1U] = value;
    }
  }

  // Leave the sense node discharged between scans
  gpio_bits_write(EC_DISCHARGE_PORT, EC_DISCHARGE_PIN, FALSE);
}

void analog_init(void) {
  adc_base_config_type adc_base_struct;
  gpio_init_type gpio_init_struct;

  crm_periph_clock_enable(CRM_ADC1_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOA_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOB_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOC_PERIPH_CLOCK, TRUE);

  // Sense node discharged, rows low, multiplexers on channel 0 and disabled
  ec_gpio_output(EC_DISCHARGE_PORT, EC_DISCHARGE_PIN, GPIO_OUTPUT_OPEN_DRAIN,
                 FALSE);
  for (uint32_t i = 0; i < EC_NUM_ROWS; i++)
    ec_gpio_output(row_ports[i], row_pins[i], GPIO_OUTPUT_PUSH_PULL, FALSE);
  for (uint32_t i = 0; i < EC_NUM_MUX_SELECT_PINS; i++)
    ec_gpio_output(mux_select_ports[i], mux_select_pins[i],
                   GPIO_OUTPUT_PUSH_PULL, FALSE);
#if EC_NUM_MUX_ENABLE > 0
  for (uint32_t i = 0; i < EC_NUM_MUX_ENABLE; i++)
    ec_gpio_output(mux_enable_ports[i], mux_enable_pins[i],
                   GPIO_OUTPUT_PUSH_PULL, TRUE);
#endif

  // Amplifier output as an analog input
  gpio_default_para_init(&gpio_init_struct);
  gpio_init_struct.gpio_pins = channel_pins[EC_OUTPUT_CHANNEL];
  gpio_init_struct.gpio_mode = GPIO_MODE_ANALOG;
  gpio_init_struct.gpio_pull = GPIO_PULL_NONE;
  gpio_init(channel_ports[EC_OUTPUT_CHANNEL], &gpio_init_struct);

  // Single software-triggered conversion of the amplifier output
  adc_clock_div_set(ADC_DIV_8);
  adc_reset(ADC1);
  adc_base_default_para_init(&adc_base_struct);
  adc_base_struct.sequence_mode = FALSE;
  adc_base_struct.repeat_mode = FALSE;
  adc_base_struct.data_align = ADC_RIGHT_ALIGNMENT;
  adc_base_struct.ordinary_channel_length = 1;
  adc_base_config(ADC1, &adc_base_struct);
  adc_ordinary_channel_set(ADC1, (adc_channel_select_type)EC_OUTPUT_CHANNEL, 1,
                           EC_ADC_SAMPLE_CYCLES);
  adc_ordinary_conversion_trigger_set(ADC1, ADC12_ORDINARY_TRIG_SOFTWARE, TRUE);

  adc_enable(ADC1, TRUE);
  adc_calibration_init(ADC1);
  while (adc_calibration_init_status_get(ADC1) == SET)
    ;
  adc_calibration_start(ADC1);
  while (adc_calibration_status_get(ADC1) == SET)
    ;

  // Fill `adc_values` before the matrix reads it
  ec_scan();
}

void analog_task(void) { ec_scan(); }

uint16_t analog_read(uint8_t key) { return adc_values[key]; }
