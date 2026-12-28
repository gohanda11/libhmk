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
// Circuit (one sense amplifier per board):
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
//
// The pin and matrix tables come from `scripts/make.py` as `ec_config_t`
// initializers. A split keyboard carries both halves in one binary and picks
// the table for the detected half.

#include "hardware/hardware.h"
#include "split.h"

#include "at32f402_405.h"

#if !defined(ANALOG_EC)
#error "analog_ec.c is only built for keyboards with analog.type = \"ec\""
#endif

#if !defined(EC_ADC_SAMPLE_CYCLES)
// The amplifier output is low impedance, so a short sample time is enough.
#define EC_ADC_SAMPLE_CYCLES ADC_SAMPLETIME_7_5
#endif

typedef struct {
  // ADC channel of the sense amplifier output
  uint8_t output_channel;
  // Open-drain pin that discharges the sense node (low = discharge)
  gpio_type *discharge_port;
  uint16_t discharge_pin;
  // Push-pull row drive pins (high = charge)
  uint8_t num_rows;
  gpio_type *row_ports[EC_MAX_ROWS];
  uint16_t row_pins[EC_MAX_ROWS];
  // Multiplexer channel select pins
  uint8_t num_mux_select;
  gpio_type *mux_select_ports[EC_MAX_MUX_SELECT];
  uint16_t mux_select_pins[EC_MAX_MUX_SELECT];
  // Active-low enable pin of each multiplexer (0 = single, always enabled)
  uint8_t num_mux_enable;
  gpio_type *mux_enable_ports[EC_MAX_MUX_ENABLE];
  uint16_t mux_enable_pins[EC_MAX_MUX_ENABLE];
  // Columns = multiplexers x channels; matrix holds 1-based local key indices
  uint8_t num_cols;
  uint16_t matrix[EC_MAX_ROWS][EC_MAX_COLS];
  // Timing in microseconds
  uint16_t discharge_us;
  uint16_t charge_us;
} ec_config_t;

#if defined(SPLIT_KEYBOARD)
static const ec_config_t ec_config_left = EC_CONFIG_LEFT;
static const ec_config_t ec_config_right = EC_CONFIG_RIGHT;
#else
static const ec_config_t ec_config_single = EC_CONFIG;
#endif

// Active configuration for this board
static const ec_config_t *ec;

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

// ADC values for each key (global key index)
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

static void ec_gpio_analog(gpio_type *port, uint16_t pin) {
  gpio_init_type init;

  gpio_default_para_init(&init);
  init.gpio_pins = pin;
  init.gpio_mode = GPIO_MODE_ANALOG;
  init.gpio_pull = GPIO_PULL_NONE;
  gpio_init(port, &init);
}

// Drive the pins of the active configuration to their idle state: sense node
// discharged, rows low, multiplexers on channel 0 and disabled, output analog.
static void ec_init_pins(void) {
  ec_gpio_output(ec->discharge_port, ec->discharge_pin, GPIO_OUTPUT_OPEN_DRAIN,
                 FALSE);
  for (uint32_t i = 0; i < ec->num_rows; i++)
    ec_gpio_output(ec->row_ports[i], ec->row_pins[i], GPIO_OUTPUT_PUSH_PULL,
                   FALSE);
  for (uint32_t i = 0; i < ec->num_mux_select; i++)
    ec_gpio_output(ec->mux_select_ports[i], ec->mux_select_pins[i],
                   GPIO_OUTPUT_PUSH_PULL, FALSE);
  for (uint32_t i = 0; i < ec->num_mux_enable; i++)
    ec_gpio_output(ec->mux_enable_ports[i], ec->mux_enable_pins[i],
                   GPIO_OUTPUT_PUSH_PULL, TRUE);
  ec_gpio_analog(channel_ports[ec->output_channel],
                 channel_pins[ec->output_channel]);
  adc_ordinary_channel_set(ADC1, (adc_channel_select_type)ec->output_channel, 1,
                           EC_ADC_SAMPLE_CYCLES);
}

#if defined(SPLIT_KEYBOARD)
// Stop driving the pins of the active configuration. Used before switching to
// the other half's tables, whose pins may be wired differently.
static void ec_release_pins(void) {
  ec_gpio_analog(ec->discharge_port, ec->discharge_pin);
  for (uint32_t i = 0; i < ec->num_rows; i++)
    ec_gpio_analog(ec->row_ports[i], ec->row_pins[i]);
  for (uint32_t i = 0; i < ec->num_mux_select; i++)
    ec_gpio_analog(ec->mux_select_ports[i], ec->mux_select_pins[i]);
  for (uint32_t i = 0; i < ec->num_mux_enable; i++)
    ec_gpio_analog(ec->mux_enable_ports[i], ec->mux_enable_pins[i]);
}
#endif

static uint16_t ec_adc_convert(void) {
  adc_flag_clear(ADC1, ADC_CCE_FLAG);
  adc_ordinary_software_trigger_enable(ADC1, TRUE);
  while (adc_flag_get(ADC1, ADC_CCE_FLAG) == RESET)
    ;
  return adc_ordinary_conversion_data_get(ADC1);
}

static void ec_scan(void) {
  const uint32_t channels = 1U << ec->num_mux_select;
  const uint32_t offset = split_get_key_offset();

  for (uint32_t col = 0; col < ec->num_cols; col++) {
    const uint32_t channel = col & (channels - 1U);
    const uint32_t mux = col / channels;

    for (uint32_t i = 0; i < ec->num_mux_select; i++)
      gpio_bits_write(ec->mux_select_ports[i], ec->mux_select_pins[i],
                      (confirm_state)((channel >> i) & 1U));
    for (uint32_t i = 0; i < ec->num_mux_enable; i++)
      gpio_bits_write(ec->mux_enable_ports[i], ec->mux_enable_pins[i],
                      (confirm_state)(i != mux));

    for (uint32_t row = 0; row < ec->num_rows; row++) {
      const uint32_t key = ec->matrix[row][col];
      // A zero entry means no key; also guard against out-of-range entries so
      // a misconfigured table cannot corrupt memory.
      if (key == 0 || offset + key - 1U >= NUM_KEYS)
        continue;

      // Discharge the sense node; this also covers multiplexer settling
      gpio_bits_write(ec->discharge_port, ec->discharge_pin, FALSE);
      ec_delay_us(ec->discharge_us);

      const uint32_t primask = __get_PRIMASK();
      __disable_irq();
      // Release the sense node (open-drain high = high impedance) and step
      // the row so the key capacitance injects charge onto the sense node
      gpio_bits_write(ec->discharge_port, ec->discharge_pin, TRUE);
      gpio_bits_write(ec->row_ports[row], ec->row_pins[row], TRUE);
      ec_delay_us(ec->charge_us);
      const uint16_t value = ec_adc_convert();
      gpio_bits_write(ec->row_ports[row], ec->row_pins[row], FALSE);
      __set_PRIMASK(primask);

      adc_values[offset + key - 1U] = value;
    }
  }

  // Leave the sense node discharged between scans
  gpio_bits_write(ec->discharge_port, ec->discharge_pin, FALSE);
}

void analog_init(void) {
  adc_base_config_type adc_base_struct;

#if defined(SPLIT_KEYBOARD)
  // Handedness is detected before analog_init() for pin-based detection
  ec = split_is_left() ? &ec_config_left : &ec_config_right;
#else
  ec = &ec_config_single;
#endif

  crm_periph_clock_enable(CRM_ADC1_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOA_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOB_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOC_PERIPH_CLOCK, TRUE);

  // Single software-triggered conversion of the amplifier output
  adc_clock_div_set(ADC_DIV_8);
  adc_reset(ADC1);
  adc_base_default_para_init(&adc_base_struct);
  adc_base_struct.sequence_mode = FALSE;
  adc_base_struct.repeat_mode = FALSE;
  adc_base_struct.data_align = ADC_RIGHT_ALIGNMENT;
  adc_base_struct.ordinary_channel_length = 1;
  adc_base_config(ADC1, &adc_base_struct);
  adc_ordinary_conversion_trigger_set(ADC1, ADC12_ORDINARY_TRIG_SOFTWARE, TRUE);

  ec_init_pins();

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

#if defined(SPLIT_KEYBOARD)
void analog_reconfigure_handedness(bool is_left) {
  const ec_config_t *next = is_left ? &ec_config_left : &ec_config_right;

  if (next == ec)
    return;

  ec_release_pins();
  ec = next;
  ec_init_pins();
}
#endif // defined(SPLIT_KEYBOARD)
