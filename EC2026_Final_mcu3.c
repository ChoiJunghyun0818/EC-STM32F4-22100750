/*----------------------------------------------------------------\
@ Embedded Controller by Young-Keun Kim - Handong Global University
Author           : [Choi JungHyun]
Created          : 12-13-2026
Modified         : 12-13-2026
Language/ver     : C in VS Code 

Description      : Final Dam project MCU3 code (excavator)
/----------------------------------------------------------------*/

#include "ecSTM32F4v2.h"
#include <stdint.h>
#include <stdio.h>
#include <math.h>

//==================================================
// 1. THRESHOLDS
//==================================================

// The MPU6050 uses a 7-bit I2C address of 0x68 in this wiring; transactions shift this address left
// and append the read/write bit.
#define MPU6050_ADDR        0x68

// Accelerometer thresholds
// Thresholds are RELATIVE to the calibrated FRONT orientation, not absolute roll readings: >= +50
// degrees requests LEFT; <= -40 requests RIGHT; +/-15 degrees is the FRONT return band. The gap
// reduces chatter from small wrist movements.
#define LEFT_TH            50.0f
#define RIGHT_TH          -40.0f
#define FRONT_TH           15.0f

// Require three consecutive valid direction decisions before changing direction; at nominal 100 ms
// loop spacing this is roughly 0.2-0.3 s, not a guaranteed fixed time.
#define DIR_CONFIRM           3

// Flex sensor thresholds
// ADC compares raw 12-bit counts (0-4095), not degrees or voltage. A single sampled value above 200
// latches a DIG request. Exactly 200 holds state and clears the low-count qualification. Values
// below 200 must persist across five one-second intervals to request NO_DIG.
#define FLEX_DIG_TH         200
#define FLEX_RELAX_TH       200
#define RELAX_CONFIRM         5
#define RELAX_PERIOD_MS    1000U
// Report approximately every 1 second. After returning the arm to NO_DIG, ignore new flex requests
// for five seconds; this cooldown does not block base rotation.
#define REPORT_PERIOD_MS   1000U
#define DEFAULT_HOLD_MS    5000U

// Timing
// Flex sampling interval and normal loop delay are nominally 100 ms. Calibration takes 50 samples
// spaced by 20 ms after a 3-second preparation countdown. Time spent waiting for I2C or printing
// can lengthen the intervals.
#define SAMPLE_PERIOD       100
#define CALIB_SAMPLES        50

// atan2f returns radians. Multiply by 180/pi to work with human-readable degrees.
#define RAD_TO_DEG     57.2957795f

//==================================================
// 2. GLOBAL VARIABLES
//==================================================

// Flex sensor
// Latest ADC conversion; volatile prevents compiler assumptions about reuse but does not itself
// create an interrupt. Flex_read updates it through polling in this program.
volatile uint32_t flex_value = 0;
// Count completed low intervals, not raw ADC samples. low_active marks the first low sample;
// low_since stores TIM5 ticks at the start of the current interval.
uint32_t relax_count = 0;
static uint32_t low_since = 0;
static uint8_t low_active = 0;
// Independent timestamps drive flex sampling and debug printing without stopping the entire program
// for a full second. Despite their names, these timestamps hold 0.1 ms TIM5 ticks, not millisecond
// units.
static uint32_t last_flex_ms = 0;
static uint32_t last_report_ms = 0;
// flex_valid records whether the most recent conversion succeeded. default_hold and
// returning_to_default prevent flex triggers while returning the arm and during the post-return
// cooldown.
static int flex_valid = 0;
static uint8_t default_hold = 0;
static uint8_t returning_to_default = 0;
static uint32_t default_hold_start = 0;
// Forward declaration allows motor routines and calibration to call Flex_service before its full
// definition appears.
static void Flex_service(void);
// TIM5 counts at 10 kHz: 15,000 ticks = 1.5 seconds. Sender should repeat the mode around every 500
// ms, leaving margin before timeout. USART6 carries 9600-baud serial data (8 data bits, no parity,
// one stop bit).
#define BT_TIMEOUT_TICKS 15000U
#define BT_BAUD 9600U
// -1 = no valid heartbeat, 0/1 = park, 2/3 = active.
// system_mode = -1 means missing/expired communication, not NORMAL. S0 and S1 explicitly request
// parking; S2 and S3 are the active group.
static int system_mode = -1;
// mode_epoch is a generation number incremented when entering a different mode group or losing the
// link. It lets a running motor operation detect that the permission under which it started is no
// longer valid.
static uint32_t last_mode_tick, mode_epoch;
// calibrated enables wrist gestures after successful sensor calibration; parking_needed requests
// return to default; ack_pending queues the ASCII A reply; activating suppresses flex decisions
// while establishing a known pose.
static uint8_t calibrated, parking_needed, ack_pending, activating;
// motion_kind distinguishes ordinary/activation movement from explicit parking; motion_epoch
// captures the mode generation at the start of that operation. Zero means no current authorized
// operation.
static int motion_kind; // 1 = gesture movement, 2 = parking
static uint32_t motion_epoch;
static void BT_service(void);
static int Motion_allowed(void);
// Helpers centralize the mode checks. Active_mode relies on the receiver accepting only digits 0
// through 3.
static int Active_mode(void) { return system_mode >= 2; }
static int Off_mode(void) { return system_mode == 0 || system_mode == 1; }


// Accelerometer
// Signed 16-bit Y and Z acceleration raw values are used for roll from the gravity vector. roll is
// absolute sensor orientation, roll_default is the calibration reference and roll_relative is the
// wrapped difference.
int16_t ay = 0;
int16_t az = 0;

float roll = 0.0f;
float roll_default = 0.0f;
float roll_relative = 0.0f;

// Direction states
// An enum names the possible states, so the program can read FRONT/LEFT/RIGHT instead of
// unexplained numbers.
typedef enum
{
    FRONT,
    LEFT,
    RIGHT
} Direction;

Direction direction = FRONT;
// direction is the last accepted direction command, dir_candidate is the possible next one, and
// dir_count counts consecutive matching sensor decisions.
Direction dir_candidate = FRONT;

uint32_t dir_count = 0;

// Digging states
typedef enum
{
    NO_DIG,
    DIG
} DigState;

// Separate requested dig state from last accepted command. This allows the flex service to latch an
// arm request while the stepper is moving, without moving both mechanisms concurrently.
DigState dig_state = NO_DIG;
DigState dig_request = NO_DIG;

//==================================================
// MOTOR CALIBRATION AND CONTROL
// Servo 1 PA6 / Servo 2 PA7 / TIM3 50 Hz
// Stepper IN1 PB10, IN2 PB4, IN3 PB5, IN4 PB3
//==================================================
// Calibrated commanded arm positions in degrees: relaxed pose is M1=40 and M2=140; DIG pose is
// M1=180 and M2=0. They are mechanism-specific, not universal SG90 calibration values.
#define M1_NO_DIG       40
#define M2_NO_DIG       140
#define M1_DIG          180
#define M2_DIG          0
// These are signed absolute step-count coordinates relative to the assumed startup reference, NOT
// angles or incremental commands. FRONT=32, RIGHT=-652, LEFT=452. For FRONT to RIGHT the delta is
// -684 half-steps; for FRONT to LEFT it is +420.
#define POS_FRONT       32
#define POS_RIGHT       (-652)
#define POS_LEFT        452

// Must match the PWM range used during your calibration!
// Map the servo angle linearly to 800-2200 microsecond pulses. TIM3 repeats these every 20 ms. Each
// movement changes the target by up to 5 degrees per 20 ms, then allows 350 ms settling. The
// stepper advances one phase every nominal 2 ms (plus processing).
#define SERVO_MIN_US    800U
#define SERVO_MAX_US    2200U
#define SERVO_INCREMENT 5
#define SERVO_DELAY_MS  20
#define SERVO_SETTLE_MS 350
#define STEPPER_DELAY   2

// These variables record commanded setpoints only; they do not measure actual shaft angle.
static int motor1_angle = M1_NO_DIG;
static int motor2_angle = M2_NO_DIG;
// No home sensor: physically align the base to FRONT before reset.
static int32_t stepper_position = POS_FRONT;
// step_index selects one of eight half-step patterns. motor_pins maps bit 0..3 of each pattern to
// the corresponding PB output. STEPPER_MASK selects only those four pins so other GPIOB peripherals
// stay untouched.
static uint8_t step_index = 0;
static const uint8_t motor_pins[4] = {10, 4, 5, 3};
#define STEPPER_MASK ((1U<<10)|(1U<<4)|(1U<<5)|(1U<<3))
// Sequence in binary (bit 3..0): 0001,0011,0010,0110,0100,1100,1000,1001. Alternating
// single/two-coil energization implements half stepping using the external driver.
static const uint8_t motor_phases[8] = {1,3,2,6,4,12,8,9};

// Convert an angle from 0..180 to a pulse width: pulse_us = 800 + angle*(2200-800)/180. Integer
// division truncates fractions; caller supplies calibrated in-range angles. At 90 degrees the pulse
// is 1500 us.
static uint32_t Servo_pulse(int angle)
{
    return SERVO_MIN_US + (uint32_t)angle *
           (SERVO_MAX_US - SERVO_MIN_US) / 180U;
}

// Send the current commanded motor values to Tera Term via printf/USART2, useful for demonstrating
// which action the controller attempted.
static void Motor_print(void)
{
    printf("M1: %d deg | M2: %d deg | M3: %ld steps\r\n",
           motor1_angle, motor2_angle, (long)stepper_position);
}

// MOTOR SETUP: enable clocks, assign PA6/PA7 to TIM3, derive the timer input clock, start TIM5
// timebase, configure a shared 50 Hz PWM period, and make the four driver inputs GPIO outputs.
static void Motor_init(void)
{
    // RCC AHB1ENR bits 0 and 1 enable GPIOA and GPIOB; APB1ENR bit 1 enables TIM3. Peripheral
    // registers require their clocks. Read back enable registers before configuring the
    // peripherals.
    RCC->AHB1ENR |= 3U;
    RCC->APB1ENR |= 1U << 1;
    (void)RCC->AHB1ENR;
    (void)RCC->APB1ENR;

    // PA6/PA7 AF2 TIM3 PWM channels 1 and 2
    // MODER uses two bits per pin. Clear PA6/PA7 fields then set 10 (alternate function). Set
    // output type to push-pull and no internal pull resistors. AFRL uses four bits per pin; AF2
    // connects both pins to TIM3 channels 1 and 2.
    GPIOA->MODER = (GPIOA->MODER & ~((3U<<12)|(3U<<14))) |
                   (2U<<12)|(2U<<14);
    GPIOA->OTYPER &= ~((1U<<6)|(1U<<7));
    GPIOA->PUPDR &= ~((3U<<12)|(3U<<14));
    GPIOA->AFR[0] = (GPIOA->AFR[0] & ~((15U<<24)|(15U<<28))) |
                    (2U<<24)|(2U<<28);
    // Refresh SystemCoreClock, derive the APB1 prescaler from RCC CFGR PPRE1 bits 12:10. Encodings
    // 0..3 mean /1, then /2,/4,/8,/16. With ordinary TIMPRE, timer clock equals PCLK1 for /1 or
    // twice PCLK1 otherwise.
    SystemCoreClockUpdate();
    uint32_t pre = (RCC->CFGR >> 10) & 7U;
    uint32_t div = pre < 4 ? 1U : (1U << (pre-3U));
    uint32_t timer_clk = SystemCoreClock / div;
    if (div != 1) timer_clk *= 2U;
    // Account for the STM32F411 TIMPRE option: if set, APB divisors <=4 use HCLK; larger divisors
    // use 4*PCLK1. This avoids assuming a fixed timer clock.
    // F411 TIMPRE alternative clock configuration
    if (RCC->DCKCFGR & (1U << 24))
        timer_clk = div <= 4 ? SystemCoreClock : 4U * (SystemCoreClock / div);
    // TIM5: independent 0.1 ms free-running clock (no interrupt).
    // TIM5 is a 32-bit free-running upcounter. PSC divides input by PSC+1 to target 10,000
    // counts/s; ARR=0xFFFFFFFF defines maximum period. EGR UG loads the prescaler, CNT resets the
    // count and CR1 CEN starts it. This timer has no interrupt in this code.
    RCC->APB1ENR |= (1U << 3);
    (void)RCC->APB1ENR;
    TIM5->CR1 = 0;
    TIM5->PSC = timer_clk / 10000U - 1U;
    TIM5->ARR = 0xFFFFFFFFU;
    TIM5->EGR = 1U;
    TIM5->CNT = 0;
    TIM5->CR1 = 1U;
    // Configure TIM3 while disabled and with channel outputs off. PSC creates approximately 1 MHz
    // counter clock; 1 count = 1 us. ARR=19999 produces 20,000 counts = 20 ms = 50 Hz.
    TIM3->CR1 = 0;
    TIM3->CCER = 0;
    TIM3->PSC = timer_clk / 1000000U - 1U;
    TIM3->ARR = 19999U;
    // CCMR1 configures both channels in PWM mode 1 (OCxM=110) and enables compare preload bits so
    // new pulse widths take effect on update. Counter output is active while CNT < CCRx in this
    // configuration.
    TIM3->CCMR1 = (6U<<4)|(1U<<3)|(6U<<12)|(1U<<11);
    // CCR1 and CCR2 hold each servo's pulse width in counter ticks; at 1 MHz a tick is one
    // microsecond. Initial pulses command the NO_DIG arm configuration immediately when PWM starts.
    TIM3->CCR1 = Servo_pulse(motor1_angle);
    TIM3->CCR2 = Servo_pulse(motor2_angle);
    // CR1 ARPE enables ARR preload; EGR UG transfers buffered configuration. CCER enables CH1 and
    // CH2 with default active-high polarity; CR1 CEN starts TIM3.
    TIM3->CR1 = 1U<<7;
    TIM3->EGR = 1U;
    TIM3->CCER = (1U<<0)|(1U<<4);
    TIM3->CR1 |= 1U;

    // Only modify stepper pins, preserving PB8/PB9 I2C.
    // BSRR upper half resets chosen pins atomically (initially all driver inputs low). Configure
    // each of the four pins as output mode 01, push-pull and no pulls. Preserve PB8/PB9 which are
    // already assigned to I2C.
    GPIOB->BSRR = STEPPER_MASK << 16;
    for (int i=0; i<4; i++) {
        uint32_t pin = motor_pins[i];
        GPIOB->MODER = (GPIOB->MODER & ~(3U<<(2U*pin))) |
                       (1U<<(2U*pin));
        GPIOB->OTYPER &= ~(1U<<pin);
        GPIOB->PUPDR &= ~(3U<<(2U*pin));
    }
}

// BLUETOOTH UART SETUP: this initializes USART6 on the STM32, not the HC-05's radio pairing or AT
// command settings. A wireless serial link must have been established separately.
static void BT_init(void)
{
    // GPIOA is on AHB1; USART6 is on APB2 (bit 5). Enable these clocks before configuring pins and
    // USART registers.
    RCC->AHB1ENR |= 1U;
    RCC->APB2ENR |= (1U << 5);
    (void)RCC->APB2ENR;
    // PA11 and PA12 are selected as alternate function 10. AFRH fields at bits 15:12 and 19:16
    // select AF8 (USART6 TX/RX). TX/RX are crossed to the HC-05; configure push-pull with a pull-up
    // on RX to favor the idle-high UART level.
    GPIOA->MODER = (GPIOA->MODER & ~((3U<<22)|(3U<<24))) |
                   (2U<<22)|(2U<<24);
    GPIOA->AFR[1] = (GPIOA->AFR[1] & ~((15U<<12)|(15U<<16))) |
                    (8U<<12)|(8U<<16);
    GPIOA->OTYPER &= ~((1U<<11)|(1U<<12));
    GPIOA->PUPDR = (GPIOA->PUPDR & ~((3U<<22)|(3U<<24))) | (1U<<24);
    // USART6 baud is based on PCLK2, not the doubled timer clock. Decode PPRE2 bits 15:13 to derive
    // that bus frequency.
    SystemCoreClockUpdate();
    uint32_t pre = (RCC->CFGR >> 13) & 7U;
    uint32_t div = pre < 4 ? 1U : (1U << (pre-3U));
    uint32_t pclk = SystemCoreClock / div;
    // Reset CR1/CR2/CR3 configuration: 8-bit word, no parity, one stop bit, no hardware flow
    // control, no RX interrupt, oversampling by 16. BRR uses the rounded PCLK2/baud ratio for this
    // mode.
    USART6->CR1 = 0;
    USART6->CR2 = 0;
    USART6->CR3 = 0;
    USART6->BRR = (pclk + BT_BAUD/2U) / BT_BAUD;
    // UE (bit 13) enables USART, TE (bit 3) enables transmit, RE (bit 2) enables receive. USART6 is
    // serviced by polling, not an ISR.
    USART6->CR1 = (1U<<13)|(1U<<3)|(1U<<2);
}

// A single ASCII digit or S-prefixed digit is accepted (e.g. S2).
// Sender must repeat its state every 500 ms; ACK is ASCII A.
// BLUETOOTH RECEIVE / HEARTBEAT: consume available bytes, recognize mode digits, acknowledge
// receipt and invalidate expired commands. This routine runs frequently during usual motion delays
// as well as from the main loop.
static void BT_service(void)
{
    uint32_t sr;
    // RXNE (SR bit 5) indicates a byte, and SR bits 0..3 are parity, framing, noise and overrun
    // errors. Read SR followed by DR to clear these receive conditions. Discard bytes with reported
    // errors or no RXNE.
    while ((sr = USART6->SR) & ((1U<<5)|15U)) {
        uint8_t c = (uint8_t)USART6->DR;
        if ((sr & 15U) || !(sr & (1U<<5))) continue;
        // This parser accepts any standalone ASCII digit 0..3 and ignores non-digits, including the
        // S prefix and newline. Therefore S2 is accepted because its '2' arrives; there is no
        // strict frame validation. Subtract ASCII '0' to obtain integer 2.
        if (c >= '0' && c <= '3') {
            int next = c - '0';
            // Integer division by 2 groups S0/S1 together and S2/S3 together. Repeated heartbeats
            // and changes within the same group do not restart calibration or cancel motion.
            int old_group = system_mode < 0 ? -1 : system_mode / 2;
            // On group transition, advance the epoch so old motion must abort; clear calibration
            // and schedule parking if the new group is OFF.
            if (old_group != next / 2) {
                mode_epoch++;
                calibrated = 0;
                if (next < 2) parking_needed = 1;
            }
            // Record valid mode and refresh heartbeat timestamp; set ACK pending so sender can
            // confirm that the command was received (not that movement has completed).
            system_mode = next;
            last_mode_tick = TIM5->CNT;
            ack_pending = 1;
        }
    }
    // TXE (SR bit 7) indicates the transmit data register can accept a new byte. Send ASCII A
    // without blocking for the entire serial transmission. Multiple pending receipts can share one
    // ACK flag.
    if (ack_pending && (USART6->SR & (1U<<7))) {
        USART6->DR = 'A';
        ack_pending = 0;
    }
    // Unsigned timestamp subtraction works across a normal counter rollover. After >=15,000 ticks
    // with no valid mode, mark unknown, invalidate authorization and clear parking request. This
    // intentionally holds the last command rather than moving blindly to FRONT on link loss.
    if (system_mode >= 0 && (uint32_t)(TIM5->CNT-last_mode_tick) >= BT_TIMEOUT_TICKS) {
        system_mode = -1;
        mode_epoch++;
        calibrated = 0;
        parking_needed = 0;
        printf("BLUETOOTH TIMEOUT - HOLD POSITION\r\n");
    }
}

// MOTION INTERLOCK: process any incoming mode before evaluating permission. A movement may continue
// only if its captured epoch equals the current epoch and it is the appropriate type for the
// current mode.
static int Motion_allowed(void)
{
    BT_service();
    return motion_epoch == mode_epoch &&
           ((motion_kind == 1 && Active_mode() && calibrated) ||
            (motion_kind == 2 && Off_mode()));
}

// Advance a commanded servo angle toward its target in 5-degree steps. Clamp the last
// increment/decrement to avoid overshooting and return the current value when already at target.
static int Servo_next(int current, int target)
{
    if (current < target) {
        current += SERVO_INCREMENT;
        return current > target ? target : current;
    }
    if (current > target) {
        current -= SERVO_INCREMENT;
        return current < target ? target : current;
    }
    return current;
}

// Move the two arm servos gradually, then allow time to settle.
// ARM MOVEMENT: choose both servo targets based on DIG vs NO_DIG. Both servos move together, while
// the base is not stepped by this function.
static void Arm_move(DigState target)
{
    int m1 = target == DIG ? M1_DIG : M1_NO_DIG;
    int m2 = target == DIG ? M2_DIG : M2_NO_DIG;
    // Do not begin movement if authorization was revoked. Return early if both commanded angles
    // already match their targets.
    if (!Motion_allowed()) return;
    if (motor1_angle == m1 && motor2_angle == m2) return;
    // Repeat until both commanded angles reach the target. Update each PWM compare register rather
    // than using blocking full-angle commands. Service flex and Bluetooth every increment, then
    // check whether this motion is still permitted.
    while (motor1_angle != m1 || motor2_angle != m2) {
        motor1_angle = Servo_next(motor1_angle, m1);
        motor2_angle = Servo_next(motor2_angle, m2);
        TIM3->CCR1 = Servo_pulse(motor1_angle);
        TIM3->CCR2 = Servo_pulse(motor2_angle);
        delay_ms(SERVO_DELAY_MS);
        Flex_service();
        if (!Motion_allowed()) return;
    }
    // Allow 350 ms for the physical mechanism to settle, checking communications approximately
    // every 10 ms. No physical encoder feedback is used to verify target attainment.
    for (int i = 0; i < SERVO_SETTLE_MS; i += 10) {
        delay_ms(10);
        Flex_service();
        if (!Motion_allowed()) return;
    }
    Motor_print();
}

// STEPPER OUTPUT: decode one phase pattern into the actual GPIOB pin mask and update all four
// outputs together. Driver inputs control coil switching; do not drive motor coils directly from
// MCU pins.
static void Stepper_output(uint8_t phase)
{
    uint32_t out = 0;
    for (int i=0; i<4; i++)
        if (motor_phases[phase] & (1U<<i)) out |= 1U<<motor_pins[i];
    // BSRR lower 16 bits set selected outputs, upper 16 bits reset the remaining masked outputs.
    // This avoids separate set/reset operations and preserves unrelated PB pins.
    GPIOB->BSRR = out | ((STEPPER_MASK & ~out)<<16);
}

// BASE MOVEMENT: move from the stored step count to an absolute target by changing the phase index
// and adding or subtracting one count per iteration.
static void Stepper_move_to(int32_t target)
{
    // Skip movement if unauthorized or target already reached. Reapply the saved phase first to
    // energize the motor.
    if (!Motion_allowed() || target == stepper_position) return;
    // Energize current phase before starting movement.
    Stepper_output(step_index);
    delay_ms(STEPPER_DELAY);
    while (stepper_position != target) {
        // Choose signed direction according to target minus current position. Modulo 8 wraps the
        // phase index; adding 7 is equivalent to subtracting 1 modulo 8.
        int dir = target > stepper_position ? 1 : -1;
        step_index = (uint8_t)((step_index + (dir > 0 ? 1 : 7)) % 8);
        Stepper_output(step_index);
        // Update the estimated position after issuing the coil pattern. Pause 2 ms and service
        // sensors and Bluetooth so mode changes can interrupt a long rotation. Missed physical
        // steps are not detected.
        stepper_position += dir;
        delay_ms(STEPPER_DELAY);
        Flex_service();
        if (!Motion_allowed()) return;
    }
    // Keep last coil pattern energized for holding torque; wait about 100 ms for settling while
    // continuing service. This may consume current and heat the driver/motor.
    // Retain holding torque. No arm movement during this function.
    for (int i=0; i<10; i++) {
        delay_ms(10); Flex_service();
        if (!Motion_allowed()) return;
    }
    Motor_print();
}

// Map the confirmed direction to the corresponding calibrated absolute step position. No change to
// either servo angle occurs here, so the base can rotate with either arm pose.
static void Rotate_to(Direction target)
{
    int32_t pos = target == LEFT ? POS_LEFT :
                  target == RIGHT ? POS_RIGHT : POS_FRONT;
    if (pos == stepper_position) return;
    Stepper_move_to(pos);
    // Rotation never changes the arm position.
}

//==================================================
// 3. FLEX SENSOR INITIALIZATION
// PA0 = ADC1 Channel 0
//==================================================

// FLEX ADC SETUP: PA0 supplies an analog voltage from the flex-sensor circuit to ADC1 channel 0.
// The raw reading is calibrated empirically against gestures, not converted into a precise finger
// angle.
static void Flex_init(void)
{
    // Enable GPIOA and ADC1 clocks
    // AHB1 bit 0 enables GPIOA; APB2 bit 8 enables ADC1.
    RCC->AHB1ENR |= (1U << 0);
    RCC->APB2ENR |= (1U << 8);

    // PA0 analog mode
    // MODER=11 selects analog mode; PUPDR=00 disables internal pulls so they do not intentionally
    // alter the sensor voltage divider.
    GPIOA->MODER |= (3U << 0);
    GPIOA->PUPDR &= ~(3U << 0);

    // ADC prescaler: PCLK2 / 4
    // Common ADC prescaler ADCPRE bits 17:16 = 01, dividing PCLK2 by four. ADC control registers
    // zeroed select 12-bit, regular single conversion, no continuous conversion/interrupts.
    ADC->CCR &= ~(3U << 16);
    ADC->CCR |=  (1U << 16);

    // 12-bit single conversion
    ADC1->CR1 = 0;
    ADC1->CR2 = 0;

    // Sampling time: 480 cycles
    // SMPR2 channel 0 field selects 480 ADC cycles sample time; the longer acquisition lets the ADC
    // input sample capacitor settle.
    ADC1->SMPR2 |= (7U << 0);

    // ADC channel 0
    // SQR1 length field zero means one regular conversion; SQR3 first slot zero selects channel 0.
    // CR2 ADON bit enables the ADC; wait 1 ms before reading.
    ADC1->SQR1 = 0;
    ADC1->SQR3 = 0;

    // Enable ADC
    ADC1->CR2 |= (1U << 0);

    delay_ms(1);
}

//==================================================
// 4. FLEX SENSOR READING
//==================================================

// ADC READ: start one conversion in software, poll End Of Conversion and return success/failure.
// Timeout counts CPU loop iterations, not milliseconds, so failure is bounded but depends on
// clock/compiler.
static int Flex_read(void)
{
    uint32_t timeout = 100000;

    // Start conversion
    // SWSTART is CR2 bit 30. EOC is SR bit 1. After conversion, read DR to obtain the raw result
    // and clear EOC under this configuration.
    ADC1->CR2 |= (1U << 30);

    // Wait for End of Conversion
    while (!(ADC1->SR & (1U << 1)))
    {
        if (--timeout == 0)
            return 0;
    }

    // Only update flex_value after EOC; otherwise return 0 and leave the previous value. Caller
    // uses flex_valid to avoid interpreting a failed reading as a new gesture.
    flex_value = ADC1->DR;

    return 1;
}

//==================================================
// 5. I2C INITIALIZATION
// PB8 = SCL
// PB9 = SDA
//==================================================

// I2C1 SETUP: configure PB8 SCL and PB9 SDA, assign AF4, and set standard-mode bus timing for an
// assumed PCLK1 of 42 MHz. This assumption must match the RCC clock setup.
static void Sensor_I2C_init(void)
{
    // Enable GPIOB and I2C1 clocks
    // GPIOB clock is AHB1 bit 1 and I2C1 clock is APB1 bit 21. Pulse I2C1 peripheral reset to clear
    // a previous transaction/configuration.
    RCC->AHB1ENR |= (1U << 1);
    RCC->APB1ENR |= (1U << 21);

    // Reset I2C1
    RCC->APB1RSTR |=  (1U << 21);
    RCC->APB1RSTR &= ~(1U << 21);

    // Alternate function mode
    // MODER fields for pin 8/9 select alternate function mode. I2C is open-drain: lines are driven
    // low or released high through pull-ups, rather than driven high by a push-pull output.
    GPIOB->MODER &= ~((3U << 16) |
                      (3U << 18));

    GPIOB->MODER |=  ((2U << 16) |
                      (2U << 18));

    // Open-drain
    GPIOB->OTYPER |= (1U << 8) |
                     (1U << 9);

    // Pull-up
    // Set PUPDR fields to pull-up and OSPEEDR to high speed. Internal pulls are weak; actual
    // external I2C pull-ups should be suitable for the sensor bus.
    GPIOB->PUPDR &= ~((3U << 16) |
                      (3U << 18));

    GPIOB->PUPDR |=  ((1U << 16) |
                      (1U << 18));

    // High speed
    GPIOB->OSPEEDR |= (3U << 16) |
                      (3U << 18);

    // AF4 = I2C1
    // AFRH controls pins 8..15; its first two nibbles select AF4 for I2C1. CR1=0 disables PE while
    // setting timing.
    GPIOB->AFR[1] &= ~((0xFU << 0) |
                       (0xFU << 4));

    GPIOB->AFR[1] |=  ((4U << 0) |
                       (4U << 4));

    // Disable I2C during configuration
    I2C1->CR1 = 0;

    // APB1 = 42 MHz
    // I2C frequency = 100 kHz
    // CR2 FREQ=42 MHz, CCR=210 in standard mode gives SCL=42 MHz/(2*210)=100 kHz. TRISE=43
    // corresponds to the standard-mode 1000 ns rise-time limit plus one clock. These settings are
    // clock-dependent.
    I2C1->CR2 = 42;
    I2C1->CCR = 210;
    I2C1->TRISE = 43;

    // Enable I2C
    // Set PE (CR1 bit 0) to enable I2C1 after configuring timing.
    I2C1->CR1 |= (1U << 0);
}

//==================================================
// 6. I2C SUPPORT FUNCTIONS
//==================================================

// I2C helper: wait for a requested SR1 flag, but abort on bus error (BERR bit 8), arbitration loss
// (ARLO bit 9), acknowledge failure (AF bit 10) or exhausted loop timeout. Returns 1 on success, 0
// on failure.
static int Sensor_I2C_wait(uint32_t flag)
{
    uint32_t timeout = 100000;

    while (!(I2C1->SR1 & flag))
    {
        if (I2C1->SR1 & ((1U << 8) |
                         (1U << 9) |
                         (1U << 10)))
        {
            return 0;
        }

        if (--timeout == 0)
            return 0;
    }

    return 1;
}

// BUSY is SR2 bit 1; poll until bus is idle before a new transaction or after STOP. Timeout
// prevents an indefinitely blocked bus from freezing the program in this helper.
static int Sensor_I2C_idle(void)
{
    uint32_t timeout = 100000;

    while (I2C1->SR2 & (1U << 1))
    {
        if (--timeout == 0)
            return 0;
    }

    return 1;
}

// ADDR is cleared by the hardware-defined sequence of reading SR1 followed by SR2. The void casts
// intentionally discard returned register values while performing the reads.
static void Sensor_clear_ADDR(void)
{
    (void)I2C1->SR1;
    (void)I2C1->SR2;
}

// ERROR RECOVERY: request STOP, clear the selected I2C error flags, and restore normal ACK=1/POS=0
// to prepare another attempt. This is not full physical recovery of a stuck-low SDA/SCL bus.
static void Sensor_I2C_error(void)
{
    // Generate STOP
    I2C1->CR1 |= (1U << 9);

    // Clear error flags
    I2C1->SR1 &= ~((1U << 8) |
                   (1U << 9) |
                   (1U << 10));

    // Restore ACK/POS configuration
    I2C1->CR1 &= ~(1U << 11);
    I2C1->CR1 |=  (1U << 10);
}

//==================================================
// 7. MPU6050 WRITE REGISTER
//==================================================

// MPU WRITE: send a register address and one byte to the MPU6050. Transaction: START -> address+W
// -> register index -> data -> STOP. Each stage checks status; on an error it exits through the
// shared cleanup label.
static int MPU_write(uint8_t reg, uint8_t data)
{
    if (!Sensor_I2C_idle())
        return 0;

    // START
    // CR1 START bit 8 requests a START; SB (SR1 bit 0) confirms it. Send 7-bit device address
    // shifted left; low bit 0 selects write.
    I2C1->CR1 |= (1U << 8);

    if (!Sensor_I2C_wait(1U << 0))
        goto error;

    // Device address + WRITE
    I2C1->DR = MPU6050_ADDR << 1;

    // ADDR (SR1 bit 1) signals addressed slave acknowledgement. Clear ADDR before proceeding to
    // data transmission.
    if (!Sensor_I2C_wait(1U << 1))
        goto error;

    Sensor_clear_ADDR();

    // Register address
    // DR gets the target device register index. TXE (SR1 bit 7) means transmit data register is
    // empty and ready for another byte.
    I2C1->DR = reg;

    if (!Sensor_I2C_wait(1U << 7))
        goto error;

    // Register data
    // Write actual register data then wait for BTF (SR1 bit 2), ensuring both data and shift
    // registers complete transfer before STOP.
    I2C1->DR = data;

    if (!Sensor_I2C_wait(1U << 2))
        goto error;

    // STOP
    // CR1 STOP bit 9 requests bus termination; return status 1. Errors use goto to reuse cleanup
    // instead of duplicating STOP/error logic at every stage.
    I2C1->CR1 |= (1U << 9);

    return 1;

error:
    Sensor_I2C_error();
    return 0;
}

//==================================================
// 8. MPU6050 READ REGISTERS
// Burst reading for coherent sensor measurements
//==================================================

// MPU BURST READ: read length consecutive bytes into the caller's buffer. First perform a write
// transaction to select register, then repeated START and read. Separate one-, two-, and multi-byte
// sequences handle the STM32's last-byte ACK/NACK timing.
static int MPU_read(uint8_t reg,
                    uint8_t *data,
                    uint32_t length)
{
    // primask preserves prior CPU interrupt mask so critical I2C sequences can temporarily disable
    // interrupts without permanently changing the interrupt state. remaining tracks unread bytes
    // for a multi-byte read.
    uint32_t primask;
    uint32_t remaining = length;

    // Reject zero-length reads and busy bus; restore default ACK and POS bits before starting a
    // transaction.
    if (length == 0)
        return 0;

    if (!Sensor_I2C_idle())
        return 0;

    // Default ACK and POS
    I2C1->CR1 |=  (1U << 10);
    I2C1->CR1 &= ~(1U << 11);

    // START
    // Write phase selects the starting register: START, slave address with R/W=0, clear ADDR, write
    // register address, wait BTF.
    I2C1->CR1 |= (1U << 8);

    if (!Sensor_I2C_wait(1U << 0))
        goto error;

    // Device address + WRITE
    I2C1->DR = MPU6050_ADDR << 1;

    if (!Sensor_I2C_wait(1U << 1))
        goto error;

    Sensor_clear_ADDR();

    // Select register
    I2C1->DR = reg;

    if (!Sensor_I2C_wait(1U << 2))
        goto error;

    // Repeated START
    // Repeated START keeps the bus for the read phase without a STOP in between. Address with low
    // bit 1 selects slave read; wait until ADDR is raised.
    I2C1->CR1 |= (1U << 8);

    if (!Sensor_I2C_wait(1U << 0))
        goto error;

    // Device address + READ
    I2C1->DR = (MPU6050_ADDR << 1) | 1U;

    if (!Sensor_I2C_wait(1U << 1))
        goto error;

    // Single-byte reception
    // ONE BYTE: disable ACK before clearing ADDR, so hardware sends NACK for the only byte. Protect
    // ADDR clear and STOP sequence from interruption, restore PRIMASK, wait RXNE and read DR.
    if (length == 1)
    {
        I2C1->CR1 &= ~(1U << 10);

        // __get_PRIMASK reads the existing interrupt mask; __disable_irq masks interrupts briefly;
        // __set_PRIMASK restores the previous state. This prevents timing-sensitive read/STOP
        // sequences from being interrupted.
        primask = __get_PRIMASK();
        __disable_irq();

        Sensor_clear_ADDR();
        I2C1->CR1 |= (1U << 9);

        __set_PRIMASK(primask);

        if (!Sensor_I2C_wait(1U << 6))
            goto error;

        data[0] = (uint8_t)I2C1->DR;
    }

    // Two-byte reception
    // TWO BYTES: POS selects the ACK/NACK position for the next byte. Clear ACK after clearing ADDR
    // in a short critical section; wait BTF to indicate two bytes are available.
    else if (length == 2)
    {
        I2C1->CR1 |= (1U << 11);

        primask = __get_PRIMASK();
        __disable_irq();

        Sensor_clear_ADDR();
        I2C1->CR1 &= ~(1U << 10);

        __set_PRIMASK(primask);

        if (!Sensor_I2C_wait(1U << 2))
            goto error;

        // With both final bytes ready, briefly mask interrupts, generate STOP, read DR twice and
        // restore the previous interrupt mask.
        primask = __get_PRIMASK();
        __disable_irq();

        I2C1->CR1 |= (1U << 9);

        data[0] = (uint8_t)I2C1->DR;
        data[1] = (uint8_t)I2C1->DR;

        __set_PRIMASK(primask);
    }

    // Three or more bytes
    // THREE OR MORE: after clearing ADDR, leave ACK enabled for ordinary bytes. Read while
    // remaining>3 whenever RXNE is set; pointer increment writes consecutive buffer addresses.
    else
    {
        Sensor_clear_ADDR();

        while (remaining > 3)
        {
            if (!Sensor_I2C_wait(1U << 6))
                goto error;

            *data++ = (uint8_t)I2C1->DR;
            remaining--;
        }

        // At three bytes remaining, wait BTF, disable ACK and read the third-from-last
        // byte. Wait BTF again for the final two bytes.
        // Last three bytes
        if (!Sensor_I2C_wait(1U << 2))
            goto error;

        // NACK final byte
        I2C1->CR1 &= ~(1U << 10);

        *data++ = (uint8_t)I2C1->DR;

        if (!Sensor_I2C_wait(1U << 2))
            goto error;

        // Mask interrupts for STOP plus final two DR reads; this finishes the burst with the last
        // byte NACKed. Restore the previous mask immediately.
        primask = __get_PRIMASK();
        __disable_irq();

        // STOP
        I2C1->CR1 |= (1U << 9);

        *data++ = (uint8_t)I2C1->DR;
        *data   = (uint8_t)I2C1->DR;

        __set_PRIMASK(primask);
    }

    // Confirm bus idle after STOP and restore ACK/POS defaults; report success. On any failed flag
    // wait, use cleanup and return 0.
    // Wait for bus to become idle
    if (!Sensor_I2C_idle())
        goto error;

    // Restore ACK/POS
    I2C1->CR1 |=  (1U << 10);
    I2C1->CR1 &= ~(1U << 11);

    return 1;

error:
    Sensor_I2C_error();
    return 0;
}

//==================================================
// 9. ACCELEROMETER INITIALIZATION
//==================================================

// SENSOR STARTUP: verify device identity before enabling measurements. WHO_AM_I register 0x75 must
// return 0x68; if the I2C read fails or ID differs, calibration cannot proceed.
static int Accelerometer_init(void)
{
    uint8_t id = 0;

    // Check WHO_AM_I
    if (!MPU_read(0x75, &id, 1))
        return 0;

    if (id != 0x68)
        return 0;

    // Wake up MPU6050
    // PWR_MGMT_1 (0x6B)=0x00 wakes the MPU6050 and selects its default internal clock. ACCEL_CONFIG
    // (0x1C)=0x00 selects +/-2g full-scale. Wait 100 ms for sensor settling.
    if (!MPU_write(0x6B, 0x00))
        return 0;

    // Accelerometer range: +/- 2g
    if (!MPU_write(0x1C, 0x00))
        return 0;

    delay_ms(100);

    return 1;
}

//==================================================
// 10. ANGLE WRAPAROUND
//
// Example:
// Current roll = -90
// Default roll = +177
// Difference   = -267
// Corrected    = +93
//==================================================

// ANGLE WRAP: atan2 produces values around -180 to +180 degrees. A direct difference can be near
// +/-360 even for a small physical movement across the branch cut. Repeated +/-360 adjustment
// converts a difference to the shortest signed angular range.
static float Normalize_angle(float angle)
{
    while (angle > 180.0f)
    {
        angle -= 360.0f;
    }

    while (angle < -180.0f)
    {
        angle += 360.0f;
    }

    return angle;
}

//==================================================
// 11. READ ACCELEROMETER
// Calculate roll from Y and Z
//==================================================

// ROLL MEASUREMENT: take a coherent burst of four bytes beginning at ACCEL_YOUT_H (0x3D),
// containing Y high/low then Z high/low.
static int Accelerometer_read(void)
{
    uint8_t data[4];

    // Read Y and Z in one I2C transaction
    if (!MPU_read(0x3D, data, 4))
        return 0;

    // Combine high byte shifted eight positions with low byte; cast to int16_t to recover the
    // signed two's-complement sensor values.
    ay = (int16_t)(((uint16_t)data[0] << 8) |
                              data[1]);

    az = (int16_t)(((uint16_t)data[2] << 8) |
                              data[3]);

    // Roll is unreliable when Y and Z
    // are both extremely close to zero
    // Reject readings where Y^2+Z^2 is below 1,000,000 raw counts squared; the projection onto the
    // Y-Z plane is too small to determine a reliable roll. This is a heuristic, not a general
    // motion filter.
    if ((float)ay * ay + (float)az * az < 1000000.0f)
        return 0;

    // Calculate roll angle
    // Compute roll=atan2(Y,Z)*180/pi, using signs and correct quadrants. Assumes gravity dominates
    // acceleration; rapid wrist motion can bias the estimate. No gyro fusion is implemented.
    roll = atan2f((float)ay, (float)az)
           * RAD_TO_DEG;

    // Calculate angle relative to FRONT
    // Subtract the calibrated FRONT roll and normalize; subsequent gesture thresholds use this
    // relative angle.
    roll_relative = Normalize_angle(
                         roll - roll_default);

    return 1;
}

//==================================================
// 12. AUTOMATIC FRONT CALIBRATION
//
// Average Y and Z before calculating roll.
// Avoid averaging +179 and -179 directly.
//==================================================

// FRONT CALIBRATION: obtain a personalized orientation baseline at each new active session. The
// user must hold the wrist in the desired forward orientation throughout the countdown and
// averaging phase.
static int Calibrate_front(void)
{
    int32_t sum_y = 0;
    int32_t sum_z = 0;

    printf("Keep your arm facing FRONT.\r\n");
    printf("Calibration starts in 3 seconds...\r\n");

    // Snapshot mode generation. Wait 300*10 ms (~3 seconds), servicing flex/BT between delays.
    // Abort if mode is no longer active or epoch changed during the countdown.
    uint32_t epoch = mode_epoch;
    for (int i=0; i<300; i++) {
        delay_ms(10); Flex_service();
        if (!Active_mode() || epoch != mode_epoch) return 0;
    }

    printf("Calibrating...\r\n");

    // Collect 50 valid acceleration readings with nominal 20 ms delay and continue servicing
    // Bluetooth. Sum Y/Z rather than angles so readings near +180/-180 do not average to a
    // misleading 0 degrees.
    for (int i = 0; i < CALIB_SAMPLES; i++)
    {
        if (!Accelerometer_read())
            return 0;

        sum_y += ay;
        sum_z += az;
        delay_ms(20); Flex_service();
        if (!Active_mode() || epoch != mode_epoch) return 0;
    }

    // Reject a calibration with both sums near zero (within +/-10,000 total counts); opposing
    // orientations or weak projections would make the baseline unreliable. The thresholds here are
    // on sums, not each individual sample.
    // Reject calibration if averaged
    // Y and Z are both close to zero
    if (sum_y > -10000 && sum_y < 10000 &&
        sum_z > -10000 && sum_z < 10000)
    {
        return 0;
    }

    // Calculate default roll
    // Angle of vector sums equals angle of mean vector because dividing both components by the same
    // count does not change atan2. Store as roll_default and reset relative roll to zero.
    roll_default = atan2f((float)sum_y,
                          (float)sum_z)
                   * RAD_TO_DEG;

    roll_relative = 0.0f;

    printf("Calibration Complete!\r\n");

    return 1;
}

//==================================================
// 13. DETERMINE REQUESTED DIRECTION
//==================================================

// DIRECTION REQUEST: finite-state logic permits FRONT->LEFT/RIGHT and LEFT/RIGHT->FRONT only. To
// switch from LEFT to RIGHT the wrist must first return to the front band and the transition must
// be confirmed.
static Direction Direction_request(void)
{
    // FRONT -> LEFT or RIGHT
    if (direction == FRONT)
    {
        // Relative +50 or more selects LEFT; -40 or less selects RIGHT. If already turned, only
        // +/-15 degrees inclusive requests a return. This separation is hysteresis for gesture
        // stability.
        if (roll_relative >= LEFT_TH)
        {
            return LEFT;
        }

        if (roll_relative <= RIGHT_TH)
        {
            return RIGHT;
        }
    }

    // LEFT or RIGHT -> FRONT
    else
    {
        if (roll_relative >= -FRONT_TH &&
            roll_relative <=  FRONT_TH)
        {
            return FRONT;
        }
    }

    // Maintain previous state
    return direction;
}

//==================================================
// 14. DIRECTION CONTROL
// Three consecutive readings required
//==================================================

// DIRECTION CONFIRMATION: filter transient movements by maintaining a candidate and a count of
// consecutive matching decisions. A repeated current direction clears any pending change.
static int Direction_control(void)
{
    Direction target = Direction_request();

    // No position change requested
    if (target == direction)
    {
        dir_candidate = direction;
        dir_count = 0;

        return 0;
    }

    // A different candidate starts at count=1; matching candidates increment up to DIR_CONFIRM.
    // This avoids overflow and requires the same requested target three times before acceptance.
    // New candidate detected
    if (target != dir_candidate)
    {
        dir_candidate = target;
        dir_count = 1;
    }
    else
    {
        if (dir_count < DIR_CONFIRM)
        {
            dir_count++;
        }
    }

    // Wait for confirmation
    if (dir_count < DIR_CONFIRM)
    {
        return 0;
    }

    // Commit direction as the commanded target, clear candidate bookkeeping, print and perform base
    // movement. Return 1 to indicate a decision was accepted, NOT that the physical base target was
    // independently verified.
    // Accept confirmed direction and complete base movement first.
    direction = target;
    dir_candidate = direction;
    dir_count = 0;

    printf("%s\r\n", direction == LEFT ? "LEFT" :
                         direction == RIGHT ? "RIGHT" : "FRONT");
    Rotate_to(direction);

    return 1;
}

//==================================================
// 15. FLEX SENSOR CRITERIA
// UPDATED THRESHOLD AND COOLDOWN
//
// ADC > 200 : DIG immediately
// ADC < 200 : Count consecutive readings
// 5 consecutive one-second low intervals : NO DIG
// ADC = 200 : HOLD and reset counter
//==================================================

// FLEX STATE DECISION: called only for successful samples during an active calibrated session, and
// not during initial activation positioning. It sets a desired dig state but never commands motor
// hardware directly.
static void Flex_check(void)
{
    // Read the independent timer. Ignore sampled spikes while the arm is returning to default.
    // During cooldown, compare elapsed ticks with 5000ms*10 ticks/ms; clear cooldown on expiry.
    uint32_t now = TIM5->CNT;
    // Ignore flex spikes during the return motion and default cooldown.
    if (returning_to_default) return;
    if (default_hold) {
        if ((uint32_t)(now - default_hold_start) < DEFAULT_HOLD_MS * 10U)
            return;
        default_hold = 0;
        printf("DEFAULT HOLD COMPLETE\r\n");
    }
    // A single successful sample >200 immediately requests DIG (latched; actual arm movement waits
    // for base movement to finish) and cancels any in-progress relax interval.
    if (flex_value > FLEX_DIG_TH) {
        dig_request = DIG;             // latch a single spike
        relax_count = 0;
        low_active = 0;
    // Exactly 200 is a hold boundary: clear low interval state without changing the requested dig
    // state.
    } else if (flex_value == FLEX_RELAX_TH) {
        relax_count = 0;
        low_active = 0;                // exactly 200: hold
    // Only qualify a relax request if the accepted arm state is DIG. First low sample starts a
    // one-second interval; later low samples increment count each completed second. Any high/equal
    // or invalid sample resets qualification.
    } else if (dig_state == DIG) {
        if (!low_active) {
            low_active = 1;
            low_since = now;
            relax_count = 0;
        // Compare elapsed time in ticks, restart interval when one second elapsed and increment
        // count up to 5. After five completed low intervals request NO_DIG. This is about five
        // seconds of observed low readings, not merely five consecutive 100 ms samples.
        } else if ((uint32_t)(now - low_since) >= RELAX_PERIOD_MS * 10U) {
            low_since = now;
            if (relax_count < RELAX_CONFIRM) relax_count++;
            if (relax_count >= RELAX_CONFIRM) dig_request = NO_DIG;
        }
    }
    // While NO DIG, low readings cannot cancel a pending DIG spike.
}

// Read flex at ~100 ms, report at ~1 s, including during motor motion.
// This function never commands a motor, so arm/base remain sequential.
// COOPERATIVE SERVICE: called from main, calibration and motor loops. It keeps the Bluetooth parser
// responsive and schedules flex sampling and debug reports without starting another motor action.
static void Flex_service(void)
{
    // Process mode before flex data. At >=1000 ticks (100ms) since last sample, read the ADC. Allow
    // flex state decisions only with valid data, active mode, completed calibration and no
    // activation positioning; otherwise reset low qualification.
    BT_service();
    uint32_t now = TIM5->CNT;
    if ((uint32_t)(now - last_flex_ms) >= SAMPLE_PERIOD * 10U) {
        last_flex_ms = now;
        flex_valid = Flex_read();
        if (flex_valid && Active_mode() && calibrated && !activating) Flex_check();
        else { relax_count = 0; low_active = 0; }
    }
    // At >=10,000 ticks (1 second), print flex validity, commanded motor positions and operating
    // state. Nested ternary chooses DISABLED, CALIBRATING, DIG, NO DIG (HOLD), or NO DIG. These are
    // software states rather than physical feedback.
    if ((uint32_t)(now - last_report_ms) >= REPORT_PERIOD_MS * 10U) {
        last_report_ms = now;
        if (flex_valid) printf("Flex: %lu | ", (unsigned long)flex_value);
        else printf("Flex: ERROR | ");
        printf("M1: %d deg | M2: %d deg | M3: %ld steps | %s | Low: %lu/5\r\n",
               motor1_angle, motor2_angle, (long)stepper_position,
               !Active_mode() ? "DISABLED" : (!calibrated ? "CALIBRATING" : (dig_state == DIG ? "DIG" : (default_hold ? "NO DIG (HOLD)" : "NO DIG"))),
               (unsigned long)relax_count);
    }
}

// DIG EXECUTION: apply pending requested arm state only at the appropriate point in main's
// sequential motion flow. If already in desired commanded state, no motor action is needed.
static void Dig_control(void)
{
    if (dig_state != dig_request) {
        dig_state = dig_request;
        printf("%s\r\n", dig_state == DIG ? "DIG" : "NO DIG");
        // When returning to NO_DIG, set returning_to_default so sensor spikes cannot immediately
        // re-trigger the arm. Arm_move drives both servos with ongoing service and authorization
        // checks.
        if (dig_state == NO_DIG) returning_to_default = 1;
        Arm_move(dig_state);
        // If mode changed while the arm was moving, do not treat interrupted motion as completed.
        // Subsequent active calibration or explicit parking restores a known commanded pose.
        if (!Motion_allowed()) return;
        if (dig_state == DIG) {
            // After commanded DIG is complete, start fresh low interval tracking; low values
            // sampled during the DIG movement cannot count toward the five-second qualification.
            // Begin five full low intervals only after reaching DIG pose.
            relax_count = 0;
            low_active = 0;
            dig_request = DIG;
        // After commanded return to NO_DIG completes, reset the counters, record start of the
        // five-second cooldown and clear returning flag. This hold applies only to new flex
        // decisions; direction logic continues.
        } else {
            relax_count = 0;
            low_active = 0;
            dig_request = NO_DIG;
            default_hold_start = TIM5->CNT;
            default_hold = 1;
            returning_to_default = 0;
            printf("DEFAULT HOLD: 5 seconds\r\n");
        }
    }
}

//==================================================
// 17. MAIN
//==================================================

// RESET SOFTWARE GESTURE STATES: clear accepted direction/dig requests, pending candidate, counters
// and hold flags. Do not reset motor step-count/angle variables here; those track the last
// commanded physical position.
static void Reset_gestures(void)
{
    direction = FRONT;
    dir_candidate = FRONT;
    dir_count = 0;
    dig_state = NO_DIG;
    dig_request = NO_DIG;
    relax_count = 0;
    low_active = 0;
    default_hold = 0;
    returning_to_default = 0;
}

// MAIN PROGRAM: one-time peripheral setup followed by a cooperative loop that prioritizes mode
// handling, parking, activation calibration, then direction and dig execution. There are no
// application-defined peripheral ISRs in this file; course SysTick support provides delay_ms.
int main(void)
{
    // Initialize system clock and SysTick first, then USART2 debug output, ADC, I2C, motors/TIM5
    // and USART6. The accelerometer itself is initialized later, when an active mode arrives.
    RCC_PLL_init();
    SysTick_init();
    USART2_init();
    Flex_init();
    Sensor_I2C_init();
    Motor_init(); // Startup pose: physically align base to FRONT first.
    BT_init();
    printf("SYSTEM READY - WAITING FOR S2/S3\r\n");
    // previous_error suppresses repeated sensor-fault prints; retry_tick/retry_wait implement a
    // delay before failed calibration attempts; seen_epoch tracks new mode groups.
    int previous_error = 0;
    uint32_t retry_tick = 0;
    uint8_t retry_wait = 0;
    uint32_t seen_epoch = mode_epoch;
    // Backdate the flex sample timestamp to allow the first sample immediately. Initialize report
    // timestamp so first periodic report occurs after the nominal interval.
    last_flex_ms = TIM5->CNT - SAMPLE_PERIOD * 10U;
    last_report_ms = TIM5->CNT;

    // Each main iteration first services Bluetooth and flex. If mode_epoch changed, allow immediate
    // retry under the new mode rather than honoring an old retry delay.
    while (1) {
        Flex_service();
        if (seen_epoch != mode_epoch) {
            seen_epoch = mode_epoch;
            retry_wait = 0;
        }
        // OFF PATH (S0/S1): run one parking operation when requested. Capture motion_kind=2 and
        // current epoch so only explicit OFF-mode return movement is permitted.
        if (Off_mode()) {
            if (parking_needed) {
                printf("S%d - RETURN TO DEFAULT\r\n", system_mode);
                motion_kind = 2;
                motion_epoch = mode_epoch;
                // Return base to FRONT first, then command both servos to NO_DIG if still allowed.
                // This is intentional sequential motion; confirm the prototype has sufficient
                // clearance for this return path.
                // Return base first, then lower arm. Verify clearance.
                Stepper_move_to(POS_FRONT);
                if (Motion_allowed()) Arm_move(NO_DIG);
                // Only clear the parking request and reset gesture states if authorization is still
                // valid after both commands. Poll again after a short delay and continue so no
                // normal gesture logic executes in OFF mode.
                if (Motion_allowed()) {
                    Reset_gestures();
                    parking_needed = 0;
                    printf("DEFAULT REACHED - DISABLED\r\n");
                }
                motion_kind = 0;
            }
            delay_ms(10);
            continue;
        }
        // UNKNOWN PATH (startup/no valid mode/timeout): wait and service communications repeatedly;
        // do not schedule parking or gesture movement. Last PWM/stepper coil outputs may remain
        // energized.
        if (!Active_mode()) { delay_ms(10); continue; }
        // ACTIVE PATH (S2/S3) with no calibration: retry prior failed initialization or calibration
        // only after 10000 timer ticks (~1 second). If a mode change occurred, abandon the old
        // attempt.
        if (!calibrated) {
            if (retry_wait && (uint32_t)(TIM5->CNT-retry_tick) < 10000U) {
                delay_ms(10); continue;
            }
            // Capture epoch, initialize the MPU6050, process Bluetooth, and verify mode before
            // beginning FRONT calibration. Verify again afterward to avoid using calibration from
            // an obsolete session.
            uint32_t epoch = mode_epoch;
            printf("S%d - KEEP WRIST FACING FRONT\r\n", system_mode);
            int ok = Accelerometer_init();
            BT_service();
            if (!Active_mode() || epoch != mode_epoch) continue;
            if (ok) ok = Calibrate_front();
            BT_service();
            if (!Active_mode() || epoch != mode_epoch) continue;
            // Failed initialization/calibration prints warning, starts retry delay, and returns to
            // loop rather than operating with an unknown wrist reference.
            if (!ok) {
                printf("CALIBRATION FAILED - RETRY\r\n");
                retry_wait = 1; retry_tick = TIM5->CNT;
                continue;
            }
            // Establish a known commanded pose before accepting gestures.
            // After link loss, use retained step count; never reset it blindly.
            // Successful activation: set activating=1 to suppress new flex requests, mark
            // calibrated so permission check can authorize restoring pose, capture motion
            // generation, move base to FRONT and arm to NO_DIG.
            activating = 1;
            calibrated = 1;
            motion_kind = 1; motion_epoch = mode_epoch;
            Stepper_move_to(POS_FRONT);
            if (Motion_allowed()) Arm_move(NO_DIG);
            activating = 0;
            // A mode interruption cancels completion of activation. Otherwise reset gesture
            // bookkeeping, clear parking and retry flags, reset fault-report history and announce
            // enabled.
            if (!Motion_allowed()) { motion_kind = 0; continue; }
            Reset_gestures();
            parking_needed = 0;
            retry_wait = 0;
            previous_error = 0;
            printf("EXCAVATOR ENABLED\r\n");
        }
        // NORMAL ACTIVE CONTROL: capture the current mode generation, obtain a fresh accelerometer
        // reading and form a two-bit sensor error mask (bit 0 MPU failure, bit 1 flex failure).
        motion_kind = 1; motion_epoch = mode_epoch;
        int accel_ok = Accelerometer_read();
        int error = (!accel_ok ? 1 : 0) | (!flex_valid ? 2 : 0);
        // Print sensor faults only when their combined mask changes; print recovered when both are
        // valid again. This avoids printing the same warning every loop.
        if (error != previous_error) {
            if (!error) printf("SENSORS RECOVERED\r\n");
            if (!accel_ok) printf("ACCELEROMETER ERROR\r\n");
            if (!flex_valid) printf("FLEX SENSOR ERROR\r\n");
            previous_error = error;
        }
        // Process rotation before dig: valid roll can trigger a blocking stepper move; invalid roll
        // resets consecutive-direction confirmation. After rotation, recheck mode and flex validity
        // before processing arm movement. This is how sequential priority is enforced.
        if (Motion_allowed()) {
            if (accel_ok) Direction_control();
            else { dir_count = 0; dir_candidate = direction; }
            if (Motion_allowed() && flex_valid) Dig_control();
        }
        // No movement in progress now. Break the nominal 100ms pause into 10ms service intervals so
        // mode data, flex readings and timeout are checked. If disabled or uncalibrated, break
        // early so main can handle the new state.
        motion_kind = 0;
        for (int i=0; i<SAMPLE_PERIOD; i+=10) {
            delay_ms(10); Flex_service();
            if (!Active_mode() || !calibrated) break;
        }
    }
}
