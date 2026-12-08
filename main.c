/*
 *      This program is free software; you can redistribute it and/or modify
 *      it under the terms of the GNU General Public License as published by
 *      the Free Software Foundation; either version 2 of the License, or
 *      (at your option) any later version.
 *
 *      This program is distributed in the hope that it will be useful,
 *      but WITHOUT ANY WARRANTY; without even the implied warranty of
 *      MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *      GNU General Public License for more details.
 *
 *      You should have received a copy of the GNU General Public License
 *      along with this program; if not, write to the Free Software
 *      Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 *      MA 02110-1301, USA.
 */

// 16 MHz Quartz resonator
// Fuse bytes E:0xFF, H:0xC9, L:0xFF -- Disable JTAG, Disable ATmega103 compatibility mode

// AVRDude for fuse bytes (16 MHz Quartz resonator)
// avrdude -pm64 -cavr910 -P/dev/ttyACM_AVR910 -b4800 -u -Uhfuse:w:0xC9:m -Ulfuse:w:0xFF:m -Uefuse:w:0xFF:m

// AVRDude for flash hex firmware
// avrdude -pm64 -cavr910 -P/dev/ttyACM_AVR910 -b4800 -Uflash:w:Cabin26A_DoseChamber.hex:a

#include <avr/io.h>
#include <avr/interrupt.h>
#include <avr/pgmspace.h>

#include <util/atomic.h>
#include <util/delay.h>
#include <util/crc16.h>
#include <util/twi.h> // for I2C

#include <ctype.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#include "i2cmaster.h"

#define SETBITS(REG, BITS)               ((REG) |= (BITS))
#define CLEARBITS(REG, BITS)            ((REG) &= ~(BITS))
#define TOGGLEBITS(REG, BITS)            ((REG) ^= (BITS))
#define SETBIT(REG, BIT)            SETBITS(REG, _BV(BIT))
#define CLEARBIT(REG, BIT)        CLEARBITS(REG, _BV(BIT))
#define TOGGLEBIT(REG, BIT)      TOGGLEBITS(REG, _BV(BIT))
#define BITSSET(REG, BITS)    (((REG) & (BITS)) == (BITS))
#define BITSCLEAR(REG, BITS)       (((REG) & (BITS)) == 0)
#define BITVAL(REG, BIT)            (((REG) >> (BIT)) & 1)

#define SETVAL(REG, BIT, value) ((value) ? \
    SETBIT(REG, BIT) : CLEARBIT(REG, BIT))

/* CPU frequency */
#ifndef F_CPU
#define F_CPU                                                16000000UL
#endif

#define CLOCK                                                      0.5F
#define PRESCALER                                                  1024
#define VALUE                   (F_CPU / (2UL * PRESCALER * CLOCK) - 1)
#define CALC_VALUE( P, F)               (F_CPU / (2UL * (P) * (F)) - 1)
#define CALC_TIME(P, T)            (F_CPU / ((P) * (1000.f / (T))) - 1)

#define SAMPLES                                                100000UL
#define SAMPLES1K                                                   100
#define SAMPLES1K_MIN                                                10
#define SAMPLES1K_MAX                                               250

#define TIME_MIN_MS                                                  50

// HP206C I2C slave address
#define HP206C_I2C_SLA                                             0xEC
#define HP206C_I2C_READ                      (HP206C_I2C_SLA + TW_READ)
#define HP206C_I2C_WRITE                    (HP206C_I2C_SLA + TW_WRITE)

const char OK_string[] PROGMEM = "OK";
const char NO_string[] PROGMEM = "NO";
const char Start_string[] PROGMEM = "Start";
const char Finish_string[] PROGMEM = "Finish";
const char Abort_string[] PROGMEM = "Abort";

PGM_P const strings[] PROGMEM = {
  OK_string,
  NO_string,
  Start_string,
  Finish_string,
  Abort_string
};

enum ChargeStateType {
  STATE_BEGIN = 0,
  STATE_CHARGE = 5,
  STATE_IDLE = 8,
  STATE_DISCHARGE = 11
};

enum ExtractionSignalType {
	EXTRACTION_IDLE,
	EXTRACTION_SIGNAL,
	EXTRACTION_START
} volatile exflag = EXTRACTION_IDLE; // slow extraction flag

volatile uint8_t code = 'N';
volatile uint8_t state = STATE_BEGIN;
volatile uint8_t t1ovf = 0; // T1 overflow counter

static uint8_t comm; // HP206C I2C command
static uint8_t data; // HP206C I2C data
static uint8_t chnl; // 2-bit channels parameter for ACD_CVT command
static uint8_t t1ovf_required = 0xFF;
static uint8_t s1k = SAMPLES1K; // samples * 1000
//volatile uint32_t samples = SAMPLES;

// delay time between extraction signal and start of acquisition
static uint16_t delay_time = 60; // '0'-'9' (0 - 450 ms, step 50 ms)
// acquisition time after delay
static uint16_t acquisition_time = 900; // '0'-'F' (100 - 1600 ms, step 100 ms)

void init(void) __attribute__((naked,section(".init3")));
static void ft245_write_rom_string(PGM_P str);
static void ft245_write_char(uint8_t c);
static void ft245_write_rom_string_number(uint8_t number);
static void ft245_write_hp206c_temperature_pressure(uint8_t adc_cvt);
static void ft245_write_external_counter(void);

static void delay_mul_10ms(uint8_t mul);
//static uint16_t get_t1_counter(void);
static void set_t1_counter(uint16_t c);

// Increment value for counter overflow
ISR(TIMER1_OVF_vect) // timer/counter-1 overflow interrupt
{
  t1ovf++;
}

// Check if overflow T1 value is equal to required value
ISR(TIMER1_COMPA_vect) // timer/counter-1 compare A interrupt
{
  if (t1ovf == t1ovf_required)
  {
//    code = 'T'; // Monitor signal interrupt
  }
}

// 33 ms delay
ISR(TIMER2_COMP_vect) // timer/counter-2 compare interrupt
{
  state++;
}

/*
ISR(INT5_vect) // INT5 interrupt (ADC data ready)
{
  samples--;
  code = 'D';
}
*/
ISR(INT6_vect) // INT6 interrupt (FT245 - interruption signal)
{
  static uint8_t buffer[3];
  static uint8_t pos;
  PORTC = 0xFF; // PORTC - Input
  DDRC = 0x00;
//  TOGGLEBIT(PORTD, PD5); // flip-flop LED-0
  loop_until_bit_is_clear(PINE, PINE6); // Wait RXF# ready to read
  CLEARBIT(PORTG, PG0); // RD# - Low level
  _delay_us(0.1); // T1+T3 time FT245 FIFO read cycle
  buffer[pos++] = PINC; // Read data
  SETBIT(PORTG, PG0);  // RD# - High level
  _delay_us(0.15); // T2 time FT245 FIFO read cycle
  PORTC = 0x00; // Port C - HiZ
  if (pos == 3)
  {
    switch (buffer[0])
    {
    case '1': // Type-1 command for HP206C (write command)
    case '3': // Type-3 command for HP206C (read data from the register)
    case '4': // Type-4 command for HP206C (read 3-byte or 6-byte ADC data)
    case 'P': // I2C HP206C get temperature and pressure
    case 'M': // Custom number for samples
      code = buffer[0];
      comm = buffer[1]; // Type-1, Type-4: command. Type-3: register address. I2C HP206C: ADC_CVT value
      break;
    case '2': // Type-2 command for HP206C (write data to the register)
    case 'O': // Frequency counter overflow value
    case 'F': // Frequency counter compare value
    case 'd': // Set delay time
    case 'D': // Set acquisition time
      code = buffer[0];
      comm = buffer[1]; // register address, or high byte (for 'O', 'F')
      data = buffer[2]; // register data, or low byte (for 'O', 'F')
      break;
    case 'a': // Start acquisition
    case 'B': // Start test acquisition
    case 'C': // T1 Counter
    case 'E': // Enable external start
    case 'e': // Disable external start
    case 'I': // Enable Hardware NCU (KC, NofAC) external interruption
    case 'i': // Enable Software NCU (KC, NofAC) external interruption
    case 'y': // K1 low
    case 'Y': // K1 high
    case 'z': // K2 low
    case 'Z': // K2 high
    case 'X': // Test data (charge-discharge acquisition)
    case 'x': // Software interrupt
      code = buffer[0];
      break;
    default:
      code = 'N';
      break;
    }
    pos = 0;
  }
}

ISR(INT7_vect) // INT7 interrupt (Extraction cycle)
{
//  SETBIT(PORTD, PD7); // LED-1 high
//  code = 'A';

//  CLEARBIT(EIMSK, INT7); // Disable INT7

  if (delay_time > 0)
  {
	OCR3A = CALC_TIME(1024, delay_time);
	SETBITS(TCCR3B, _BV(CS32) | _BV(CS30)); // start timer/counter-3 for (default 50 ms) delay time
	exflag = EXTRACTION_SIGNAL;
	code = 'l'; // dose camera charging
  }
  else
  {
    OCR3A = CALC_TIME(1024, acquisition_time);
    exflag = EXTRACTION_START;
    SETBITS(TCCR3B, _BV(CS32) | _BV(CS30)); // start timer/counter-3 for (default 900 ms) acquisition time
	code = 'L'; // extraction cycle started
  }
}

ISR(TIMER3_COMPA_vect) // timer/counter-3 CTC COMPA interrupt
{
  CLEARBITS(TCCR3B, _BV(CS32) | _BV(CS30)); // stop timer/counter-3
  TCNT3 = 0; // clear timer/counter-3

  switch (exflag) {
  case EXTRACTION_SIGNAL:
    OCR3A = CALC_TIME(1024, acquisition_time);
    SETBITS(TCCR3B, _BV(CS32) | _BV(CS30)); // start timer/counter-3
	exflag = EXTRACTION_START;
	code = 'L'; // extraction cycle started
	break;
  case EXTRACTION_START:
	exflag = EXTRACTION_IDLE;
	code = 'Q'; // extraction cycle finished
	break;
  default:
	break;
  }
}

int main(int argc, char** argv)
{
  while (1)
  {
    uint8_t cmd;
    // Wait for interrupt and value other than 'N'
    do
    {
      ATOMIC_BLOCK(ATOMIC_RESTORESTATE)
      {
        cmd = code;
      }
    } while (cmd == 'N');

    switch (cmd)
    {
    case '1':
      SETBIT(PORTD, PD5); // LED-0 high
      {
        uint8_t res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
        if (!res)
        {
          res = i2c_write(comm); // write command
          chnl = comm & 0x03; // update from ADC_CVT command
        }
        i2c_stop();
        ft245_write_char('1');
        ft245_write_rom_string_number(res); // OK or NO
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      code = 'N';
      break;
    case '2':
      SETBIT(PORTD, PD5); // LED-0 high
      {
        uint8_t res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
        if (!res)
        {
          res = i2c_write(comm); // write register address
          if (!res)
          {
            res = i2c_write(data); // write register value
          }
        }
        i2c_stop();
        ft245_write_char('2');
        ft245_write_rom_string_number(res); // OK or NO
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      code = 'N';
      break;
    case '3':
      SETBIT(PORTD, PD5); // LED-0 high
      {
    	uint8_t res, ret = 0;
    	res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
    	if (res)
    	{
    	  goto stop3;
    	}
        res = i2c_write(comm); // write register address
    	if (res)
    	{
    	  goto stop3;
    	}
        res = i2c_rep_start(HP206C_I2C_READ); // set device address and read mode
    	if (res)
        {
    	  goto stop3;
    	}
        ret = i2c_readNak(); // read register value
stop3:
    	i2c_stop();
        ft245_write_char('3');
        ft245_write_char(ret);
        ft245_write_rom_string_number(res); // OK or NO
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      code = 'N';
      break;
    case '4':
      SETBIT(PORTD, PD5); // LED-0 high
      {
    	uint8_t res, a[6] = {};
    	res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
    	if (res)
    	{
    	  goto stop4;
    	}
    	res = i2c_write(comm); // write READ_** command
    	if (res)
    	{
    	  goto stop4;
    	}
        res = i2c_rep_start(HP206C_I2C_READ); // set device address and read mode
    	if (res)
    	{
    	  goto stop4;
    	}
    	a[0] = i2c_readAck(); // read ADC byte 2 (5)
    	a[1] = i2c_readAck(); // read ADC byte 1 (4)
        if (chnl) // temperature channel (1 channel, last byte)
        {
          a[2] = i2c_readNak(); // read ADC byte 0
        }
        else // sensor pressure and temperature channel (2 channels, four bytes)
        {
          a[2] = i2c_readAck(); // read ADC byte 3
          a[3] = i2c_readAck(); // read ADC byte 2
          a[4] = i2c_readAck(); // read ADC byte 1
          a[5] = i2c_readNak(); // read ADC byte 0
        }
stop4:
    	i2c_stop();
    	ft245_write_char('4');
    	ft245_write_char(chnl + '0');
    	ft245_write_char(a[0]);
    	ft245_write_char(a[1]);
    	ft245_write_char(a[2]);
    	if (!chnl)
    	{
          ft245_write_char(a[3]);
          ft245_write_char(a[4]);
          ft245_write_char(a[5]);
    	}
        ft245_write_rom_string_number(res); // OK or NO
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      code = 'N';
      break;
    case 'd':
      {
        uint16_t v = (comm << CHAR_BIT) | data;
        ft245_write_char('d');
        if (v >= TIME_MIN_MS)
        {
          delay_time = v;
          ft245_write_rom_string_number(0); // OK
        }
        else
        {
          ft245_write_rom_string_number(1); // NO
        }
      }
      code = 'N';
      break;
    case 'D':
      {
        uint16_t v = (comm << CHAR_BIT) | data;
        ft245_write_char('D');
        if (v >= TIME_MIN_MS)
        {
          acquisition_time = v;
          ft245_write_rom_string_number(0); // OK
        }
        else
        {
          ft245_write_rom_string_number(1); // NO
        }
      }
      code = 'N';
      break;
    case 'O':
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // stop T1 external counter
      t1ovf_required = comm;
      ft245_write_char('O');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'F':
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // stop T1 external counter
      OCR1AL = data;
      OCR1AH = comm;
      ft245_write_char('F');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'I':
      {
        // disable/enable INT7 if it's set
    	if (bit_is_set(EIMSK, INT7))
    	{
    	  // INT7 interrupt disable
          CLEARBIT(EIMSK, INT7);
          CLEARBIT(DDRE, DDE7); // PE7 - input

          // Reset INT7 interrupt
          EIFR = _BV(INTF7);
          // INT7 interrupt enable
          SETBIT(EIMSK, INT7);
    	}
    	else
    	{
    	  CLEARBIT(DDRE, DDE7); // PE7 - input
    	}
      }
      ft245_write_char('I');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'i':
      {
        // disable/enable INT7 if it's set
    	if (bit_is_set(EIMSK, INT7))
    	{
    	  // INT7 interrupt disable
          CLEARBIT(EIMSK, INT7);
          SETBIT(DDRE, DDE7); // PE7 - output

          // Reset INT7 interrupt
          EIFR = _BV(INTF7);
          // INT7 interrupt enable
          SETBIT(EIMSK, INT7);
    	}
    	else
    	{
    	  SETBIT(DDRE, DDE7); // PE7 - output
    	}
      }
      ft245_write_char('i');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'a': // external start interrupt
    case 'A': // external start command
      ft245_write_rom_string_number(2); // Start
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      SETBIT(PORTB, PB3); // MEGA_K1 - high
      delay_mul_10ms(15); // 150 ms
      CLEARBIT( PORTB, PB3); // MEGA_K1 - low
      // Stop timer/counter-2
      CLEARBITS(TCCR2, _BV(CS22) | _BV(CS20));
      // T1 external counter
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // stop T1 external counter
      t1ovf = 0;
      set_t1_counter(0);
      TIFR = _BV(TOV1) | _BV(OCF1A); // reset TIMER1_TOV, TIMER1_COMPA interrupts
      SETBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // start T1 external counter
      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      SETBIT(PORTE, PE2); // Start ADC
      DDRC = 0xFF; // PORTC - output
      SETBIT(PORTD, PD5); // LED-0 high
      for (uint8_t i = 0; i < s1k; ++i)
      {
      	if (code != 'a' || code != 'A')
      	{
      	  break;
      	}
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
            uint8_t adc_low = PINA;
            uint8_t adc_high = PINF;

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_low; // Write ADC low byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_high; // Write ADC high byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            // next ADC strobe
            CLEARBIT(PORTE, PE3);
            SETBIT(PORTE, PE3);
          }
        }
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // PORTC - HiZ
      DDRC = 0x00;
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // Stop T1
      CLEARBIT(PORTE, PE2); // Stop ADC
      ft245_write_rom_string_number(3); // Finish
      CLEARBIT(PORTD, PD7); // LED-1 low
      delay_mul_10ms(10); // 100 ms
      SETBIT(PORTB, PB4); // MEGA_K2 - high
      delay_mul_10ms(10); // 100 ms
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      // write T1 counter with overflow
      ft245_write_external_counter();
      // write ADC_CVT==0b01001100 (0x4C) command, OSR=512
      ft245_write_hp206c_temperature_pressure(0x4C);
  	  if (code == 'a' || code == 'A')
  	  {
  	    code = 'N';
  	  }
      break;
    case 'B': // data acquisition and transfer
      ft245_write_rom_string_number(2); // Start
      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      SETBIT(PORTE, PE2); // Start ADC
      DDRC = 0xFF; // PORTC - output
      SETBIT(PORTD, PD5); // LED-0 high
      for (uint8_t i = 0; i < s1k; ++i)
      {
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
            uint8_t adc_low = PINA, adc_high = PINF;

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_low; // Write ADC low byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_high; // Write ADC high byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            // next ADC strobe
            CLEARBIT(PORTE, PE3);
            SETBIT(PORTE, PE3);
          }
        }
      }
      CLEARBIT(PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // PORTC - HiZ
      DDRC = 0x00;
      CLEARBIT(PORTE, PE2); // Stop ADC
      ft245_write_rom_string_number(3); // Finish
      code = 'N';
      break;
    case 'C':
      ft245_write_external_counter();
      code = 'N';
      break;
    case 'E': // enable external start
      // Reset INT7 interrupt
      EIFR = _BV(INTF7);
      // INT7 interrupt enable
      SETBIT(EIMSK, INT7);
      ft245_write_char('E');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'e': // disable external start
      // INT7 interrupt disable
      CLEARBIT(EIMSK, INT7);
      ft245_write_char('e');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'M': // custom number of samples multiplied by 1000
      {
        uint8_t res = 0;
        if (comm >= SAMPLES1K_MIN && comm <= SAMPLES1K_MAX)
        {
          s1k = comm;
        }
        else
        {
          s1k = SAMPLES1K;
          res = 1;
        }
        ft245_write_char('M');
        ft245_write_rom_string_number(res); // OK, NO
      }
      code = 'N';
      break;
    case 'T': // monitor counts signal
      code = 'N';
      break;
    case 'X': // Test acquisition (charge-discharge)
      state = STATE_BEGIN;
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      delay_mul_10ms(5); // 50 ms
      ft245_write_rom_string_number(2); // Start
      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      SETBIT(PORTE, PE2); // Start ADC
      DDRC = 0xFF; // PORTC - output
      SETBIT(PORTB, PB3); // MEGA_K1 - high
      // 100 ms timer delay
      TCNT2 = 0;
      TIFR = _BV(OCF2);
      SETBITS(TCCR2, _BV(CS22) | _BV(CS20));
      while (state < STATE_CHARGE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
        uint8_t adc_low = PINA, adc_high = PINF;

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_low; // Write ADC low byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_high; // Write ADC high byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        // next ADC strobe
        CLEARBIT(PORTE, PE3);
        SETBIT(PORTE, PE3);
      }
      // Stop timer/counter-2
      CLEARBITS( TCCR2, _BV(CS22) | _BV(CS20));

      CLEARBIT( PORTB, PB3); // MEGA_K1 - low
      // 100 ms timer delay
      TCNT2 = 0;
//      SETBIT( TIFR, OCF2);
      TIFR = _BV(OCF2);
      SETBITS(TCCR2, _BV(CS22) | _BV(CS20));
      while (state >= STATE_CHARGE && state < STATE_IDLE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
        uint8_t adc_low = PINA, adc_high = PINF;

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_low; // Write ADC low byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_high; // Write ADC high byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        // next ADC strobe
        CLEARBIT(PORTE, PE3);
        SETBIT(PORTE, PE3);
      }
      // Stop timer/counter-2
      CLEARBITS(TCCR2, _BV(CS22) | _BV(CS20));

      SETBIT( PORTB, PB4); // MEGA_K2 - high
      // 100 ms timer delay
      TCNT2 = 0;
//      SETBIT( TIFR, OCF2);
      TIFR = _BV(OCF2);
      SETBITS(TCCR2, _BV(CS22) | _BV(CS20));
      while (state >= STATE_IDLE && state < STATE_DISCHARGE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
        uint8_t adc_low = PINA, adc_high = PINF;

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_low; // Write ADC low byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
        PORTC = adc_high; // Write ADC high byte data
        SETBIT(PORTG, PG1); // WR - High level
        CLEARBIT(PORTG, PG1); // WR - Low level

        // next ADC strobe
        CLEARBIT(PORTE, PE3);
        SETBIT(PORTE, PE3);
      }
      CLEARBIT( PORTB, PB4); // MEGA_K2 - low

      // Stop timer/counter-2
      CLEARBITS(TCCR2, _BV(CS22) | _BV(CS20));
      SETBIT(PORTD, PD5); // LED-0 high
      for (uint8_t i = 0; i < s1k; ++i)
      {
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
            uint8_t adc_low = PINA, adc_high = PINF;

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_low; // Write ADC low byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_high; // Write ADC high byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            // next ADC strobe
            CLEARBIT(PORTE, PE3);
            SETBIT(PORTE, PE3);
          }
        }
      }
      state = STATE_BEGIN;
      CLEARBIT(PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // PORTC - HiZ
      DDRC = 0x00;
      CLEARBIT(PORTE, PE2); // Stop ADC
      CLEARBIT(PORTD, PD7); // LED-1 low
      ft245_write_rom_string_number(3); // Finish
      code = 'N';
      break;
    case 'y': // K1 low
      CLEARBIT(PORTB, PB3); // MEGA_K1 - low
      ft245_write_char('y');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'Y': // K1 high
      SETBIT(PORTB, PB3); // MEGA_K1 - high
      ft245_write_char('Y');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'z': // K2 low
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      ft245_write_char('z');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'Z': // K2 high
      SETBIT(PORTB, PB4); // MEGA_K2 - high
      ft245_write_char('Z');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'P': // HP206C get temp and pressure ADC_CVT parameter
      SETBIT(PORTD, PD5); // LED-0 high
      ft245_write_hp206c_temperature_pressure(comm);
      CLEARBIT( PORTD, PD5); // LED-0 low
      code = 'N';
      break;
    case 'l': // End of acceleration cycle
  	  SETBIT(PORTD, PD5); // LED-0 high
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      SETBIT(PORTB, PB3); // MEGA_K1 - high
      code = 'N';
      break;
    case 'L':
      SETBIT(PORTD, PD5); // LED-0 low
      SETBIT(PORTD, PD7); // LED-1 high
      CLEARBIT( PORTB, PB3); // MEGA_K1 - low
      // Stop timer/counter-2
      CLEARBITS(TCCR2, _BV(CS22) | _BV(CS20));
      // T1 external counter
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // stop T1 external counter
      t1ovf = 0;
      set_t1_counter(0);
      TIFR = _BV(TOV1) | _BV(OCF1A); // reset TIMER1_TOV, TIMER1_COMPA interrupts
      SETBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // start T1 external counter
      ft245_write_rom_string_number(2); // Start
      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      SETBIT(PORTE, PE2); // Start ADC
      DDRC = 0xFF; // PORTC - output
      for (uint8_t i = 0; i < s1k; ++i)
      {
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
        	if (code == 'Q') // stop acquisition by timer-3
        	{
        	  goto abrt;
        	}
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready
            uint8_t adc_low = PINA;
            uint8_t adc_high = PINF;

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_low; // Write ADC low byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
            PORTC = adc_high; // Write ADC high byte data
            SETBIT(PORTG, PG1); // WR - High level
            CLEARBIT(PORTG, PG1); // WR - Low level

            // next ADC strobe
            CLEARBIT(PORTE, PE3);
            SETBIT(PORTE, PE3);
          }
        }
      }
abrt:
      CLEARBIT(PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // PORTC - HiZ
      DDRC = 0x00;
      CLEARBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10)); // Stop T1
      CLEARBIT(PORTE, PE2); // Stop ADC
      ft245_write_rom_string_number(3); // Finish
      CLEARBIT(PORTD, PD7); // LED-1 low
      SETBIT(PORTB, PB4); // MEGA_K2 - high
      CLEARBIT(PORTB, PB4); // MEGA_K2 - low
      code = 'N';
      break;
    case 'x':
      // INT7 software interrupt falling edge
      CLEARBIT(PORTE, PE7);
      SETBIT(PORTE, PE7);
//      code = 'N';
      break;
    case 'N':
    default:
      code = 'N';
      break;
    }
  }
  return EXIT_SUCCESS;
}

void init(void)
{
  // Global interrupts disabled
  cli();

  // PORTA - HiZ, ADC low byte, use PINA to get a value
  // PORTF - HiZ, ADC high byte, use PINF to get a value
  SETBIT(DDRE, DDE0); // PE0 - output, test x-ray 1
  SETBIT(DDRE, DDE1); // PE1 - output, test x-ray 2
  SETBIT(DDRE, DDE2); // PE2 - output, low, ADC start signal
  SETBIT(DDRE, DDE3); // PE3 - output
  SETBIT(PORTE, PE3); // PE3 - high

  SETBIT(DDRB, DDB1); // PB1 - output, reset x-ray
  SETBIT(DDRB, DDB3); // PB3 - output, low, MEGA_K1
  SETBIT(DDRB, DDB4); // PB4 - output, low, MEGA_K2

  SETBIT(DDRG, DDG1); // PG1 - output, WR strobe signal of FT245B
  CLEARBIT(PORTG, PG1); // PG1 - low

  SETBIT(DDRG, DDG0); // PG0 - output, RD# strobe signal of FT245B
  SETBIT(PORTG, PG0); // PG0 - high

  SETBIT(PORTG, PG2); // PG2 - input, TXE# of FT245B
  SETBIT(PORTE, PE6); // PE6 - input, INT6, RXF# of FT245B

  SETBIT(PORTE, PE5); // PE5 - input, INT5, ADC data is ready
  SETBIT(PORTE, PE7); // PE7 - input, INT7, NCU (extraction cycle begins)

  SETBIT(DDRD, DDD5); // PD5 - output, LED-0
  SETBIT(PORTD, PD6); // PD6 - input, external counter T1
  SETBIT(DDRD, DDD7); // PD7 - output, LED-1

  while (bit_is_clear(PINE, PINE6)) // While RXF# is ready to read
  {
    CLEARBIT(PORTG, PG0); // RD# - Low level
    _delay_us(0.1); // T1+T3 time FT245 FIFO read cycle
    SETBIT(PORTG, PG0);  // RD# - High level
    _delay_us(0.15); // T2 time FT245 FIFO read cycle
  }

  // Timer/counter-1 -- T1 external clock
  OCR1A = 0xFFFF;
  // enable timer/counter-1 external clock source rising edge and normal mode
  SETBITS(TCCR1B, _BV(CS12) | _BV(CS11) | _BV(CS10));
  // enable timer/counter-1 overflow interrupt
  SETBIT(TIMSK, TOIE1);
//  SETBITS(TIMSK, _BV(TOIE1) | _BV(OCIE1A));
//  CLEARBIT(TIMSK, OCIE1A); // disable TIMER1_COMPA interrupt
  // reset timer/counter-1 overflow interrupt
//  SETBITS( TIFR, _BV(TOV1) | _BV(OCF1A));
  TIFR = _BV(TOV1) | _BV(OCF1A);

  // initialize timer/counter-2
  // TCNT2 = 0;
  // initialize compare value
  OCR2 = (uint8_t)CALC_VALUE(PRESCALER,31); // 32.2 ms
  // enable timer/counter-2 CTC mode, 1024 prescaler
//  SETBITS( TCCR2, _BV(WGM21) | _BV(CS22) | _BV(CS20));
  SETBIT(TCCR2, WGM21);
  // enable timer/counter-2 Output Compare A Match Interrupt
  SETBIT(TIMSK, OCIE2);
  // reset timer/counter-2 Output Compare A Match Interrupt
//  SETBIT( TIFR, OCF2);
  TIFR = _BV(OCF2);

  // Timer for spill signal
  // clear timer/counter-3 (Normal Mode)
//	TCCR3A = 0;
//	TCCR3B = 0;
  // initialize timer/counter-3
//	TCNT3 = 0;
  // initialize compare value
  OCR3A = 3124; // 3124 = 5Hz

  // enable timer/counter-3 CTC mode, 1024 prescaler
  SETBIT(TCCR3B, WGM32);
  // enable Output Compare A Match Interrupt
//	SETBIT( ETIFR, OCF3A); // Clear interrupt flag
  SETBIT(ETIMSK, OCIE3A);

  // Analog Comparator: Off
  SETBIT( ACSR, ACD);

  // External interrupt INT5, INT6, INT7
  // INT6, INT7 falling edge interrupt
  // INT5 rising edge interrupt
//  SETBITS( EICRB, _BV(ISC51) | _BV(ISC50) | _BV(ISC61) | _BV(ISC71));
  SETBITS(EICRB, _BV(ISC61) | _BV(ISC71));

  // Reset interrupts
//  SETBITS( EIFR, _BV(INTF5) | _BV(INTF6) | _BV(INTF7));
//  SETBITS( EIFR, _BV(INTF6) | _BV(INTF7));
  EIFR = _BV(INTF6) | _BV(INTF7);
  // INT5, INT6, INT7 interrupt enable
//  SETBITS( EIMSK, _BV(INT5) | _BV(INT6) | _BV(INT7));
//  SETBITS(EIMSK, _BV(INT6) | _BV(INT7));
  SETBIT(EIMSK, INT6);

  // I2C
  i2c_init();

#ifdef DEBUG
  // Reset HP206C chip
  uint8_t ack;
  ack = i2c_start(HP206C_I2C_WRITE);
  if (!ack)
  {
    ack = i2c_write(0x06); // SOFT_RST command
  }
  i2c_stop();

  if (ack)
  {
    SETBIT(PORTD, PD5);
  }
#endif

  // Global interrupts enabled
  sei();
}

void ft245_write_char(uint8_t c)
{
  DDRC = 0xFF; // PORTC - Output

  loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
  PORTC = c; // Write data
  SETBIT(PORTG, PG1); // WR - High level
//  _delay_us(0.07); // T7+T9 time FT245 FIFO write cycle
  CLEARBIT(PORTG, PG1); // WR - Low level
//  _delay_us(0.05); // T8 time FT245 FIFO write cycle

  PORTC = 0x00; // PORTC - HiZ
  DDRC = 0x00;
}

void ft245_write_rom_string_number(uint8_t num)
{
  PGM_P str = (PGM_P)pgm_read_word(strings + num);
  ft245_write_rom_string(str);
}

void ft245_write_rom_string(PGM_P str)
{
  DDRC = 0xFF; // PORTC - Output

  for (char c = pgm_read_byte(str); c; ++str, c = pgm_read_byte(str))
  {
    loop_until_bit_is_clear(PING, PING2); // Wait TXE# ready to write
    PORTC = (uint8_t)c; // Write data
    SETBIT(PORTG, PG1); // WR - High level
//    _delay_us(0.07); // T7+T9 time FT245 FIFO write cycle
    CLEARBIT(PORTG, PG1); // WR - Low level
//    _delay_us(0.05); // T8 time FT245 FIFO write cycle
  }

  PORTC = 0x00; // PORTC - HiZ
  DDRC = 0x00;
}

void delay_mul_10ms(uint8_t mul)
{
  for (uint8_t i = 0; i < mul; ++i)
  {
    _delay_ms(10.);
  }
}

void set_t1_counter(uint16_t c)
{
  uint8_t sreg = SREG;
  cli();
  TCNT1 = c;
  SREG = sreg;
}

void ft245_write_external_counter(void)
{
  ft245_write_char('C');
  ft245_write_char(TCNT1L);
  ft245_write_char(TCNT1H);
  ft245_write_char(t1ovf);
  ft245_write_rom_string_number(0); // OK
}

void ft245_write_hp206c_temperature_pressure(uint8_t adc_cvt)
{
  uint8_t res;
  uint8_t a[6] = {};
  res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
  if (res)
  {
    goto stopP;
  }
  res = i2c_write(adc_cvt); // write ADC_CVT command
  if (res)
  {
    goto stopP;
  }
  i2c_stop();

  delay_mul_10ms(13); // conversion timeout

  res = i2c_start(HP206C_I2C_WRITE); // set device address and write mode
  if (res)
  {
    goto stopP;
  }
  res = i2c_write(0x10); // write READ_PT command
  if (res)
  {
    goto stopP;
  }
  res = i2c_rep_start(HP206C_I2C_READ); // set device address and read mode
  if (res)
  {
    goto stopP;
  }
  a[0] = i2c_readAck(); // read ADC byte 5
  a[1] = i2c_readAck(); // read ADC byte 4
  a[2] = i2c_readAck(); // read ADC byte 3
  a[3] = i2c_readAck(); // read ADC byte 2
  a[4] = i2c_readAck(); // read ADC byte 1
  a[5] = i2c_readNak(); // read ADC byte 0
stopP:
  i2c_stop();
  ft245_write_char('P');
  ft245_write_char(a[0]);
  ft245_write_char(a[1]);
  ft245_write_char(a[2]);
  ft245_write_char(a[3]);
  ft245_write_char(a[4]);
  ft245_write_char(a[5]);
  ft245_write_rom_string_number(res); // OK or NO
}

