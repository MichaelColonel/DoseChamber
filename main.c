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

#include <ctype.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#define SETBITS( REG, BITS)                 ((REG) |= (BITS))
#define CLEARBITS( REG, BITS)              ((REG) &= ~(BITS))
#define TOGGLEBITS( REG, BITS)              ((REG) ^= (BITS))
#define SETBIT( REG, BIT)             SETBITS( REG, _BV(BIT))
#define CLEARBIT( REG, BIT)         CLEARBITS( REG, _BV(BIT))
#define TOGGLEBIT( REG, BIT)       TOGGLEBITS( REG, _BV(BIT))
#define BITSSET( REG, BITS)      (((REG) & (BITS)) == (BITS))
#define BITSCLEAR( REG, BITS)         (((REG) & (BITS)) == 0)
#define BITVAL( REG, BIT)              (((REG) >> (BIT)) & 1)

#define SETVAL( REG, BIT, value) ((value) ? \
		SETBIT( REG, BIT) : CLEARBIT( REG, BIT))

/* CPU frequency */
#ifndef F_CPU
#define F_CPU                                                16000000UL
#endif

#define CLOCK                                                      0.5F
#define PRESCALER                                                  1024
#define VALUE                   (F_CPU / (2UL * PRESCALER * CLOCK) - 1)
#define CALC_VALUE( P, F)               (F_CPU / (2UL * (P) * (F)) - 1)
#define SAMPLES                                                  100000

const char OK_string[] PROGMEM = "OK";
const char NO_string[] PROGMEM = "NO";
const char Start_string[] PROGMEM = "Start";
const char Finish_string[] PROGMEM = "Finish";

PGM_P const strings[] PROGMEM = {
  OK_string,
  NO_string,
  Start_string,
  Finish_string
};

enum ChargeStateType {
  STATE_BEGIN = 0,
  STATE_CHARGE = 3,
  STATE_IDLE = 6,
  STATE_DISCHARGE = 9
};

volatile uint8_t code = 'N';
volatile uint8_t state = STATE_BEGIN;
//volatile uint32_t samples = SAMPLES;

void init(void) __attribute__((naked,section(".init3")));
static void ft245_write_rom_string(PGM_P str);
static void ft245_write_char(uint8_t c);
static void ft245_write_rom_string_number(uint8_t number);

// 33 ms delay
ISR(TIMER2_COMP_vect) // timer/counter-2 compare interrupt
{
  state++;
}

// 0.25 Hz Extraction cycle timeout
ISR(TIMER3_COMPA_vect) // timer/counter-3 compare interrupt
{
  SETBIT( PORTD, PD7); // LED-1 high
  code = 'A';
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
  PORTC = 0xFF; // Port C - Input

  loop_until_bit_is_clear( PINE, PINE6); // Wait RXF# ready to read
  CLEARBIT( PORTG, PG0); // RD# - Low level
  _delay_us(0.1); // T1+T3 time FT245 FIFO read cycle
  uint8_t data = PINC; // Read data
  SETBIT( PORTG, PG0);  // RD# - High level
  _delay_us(0.15); // T2 time FT245 FIFO read cycle
  PORTC = 0x00; // Port C - HiZ
  switch (data)
  {
  case 'a': // Start acquisition
  case 'T': // Enable timer
  case 't': // Disable timer
  case 'E': // Enable external start
  case 'e': // Disable external start
  case 'X': // Test data
    code = data;
    break;
  default:
    break;
  }
}

ISR(INT7_vect) // INT7 interrupt (Extraction cycle)
{
  SETBIT( PORTD, PD7); // LED-1 high
  code = 'A';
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
    case 'a': // external start
    case 'A': // external start
//      CLEARBITS( TCCR3B, _BV(CS32) | _BV(CS31) | _BV(CS30));
//      samples = SAMPLES;
//      SETBIT( PORTE, PE2); // Start ADC
      CLEARBIT( PORTB, PB4); // MEGA_K2 - low
      SETBIT( PORTB, PB3); // MEGA_K1 - high
      _delay_ms(100.);
      CLEARBIT( PORTB, PB3); // MEGA_K1 - low

      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      SETBIT( PORTE, PE2); // Start ADC
      ft245_write_rom_string_number(2); // Start
      PORTC = 0x00; // Port C - Output
      DDRC = 0xFF;
      SETBIT( PORTD, PD5); // LED-0 high
      for (uint8_t i = 0; i < 100; ++i)
      {
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready

            loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
            PORTC = PINA; // Write ADC low byte data
            SETBIT( PORTG, PG1); // WR - High level
            CLEARBIT( PORTG, PG1); // WR - Low level

            loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
            PORTC = PINF; // Write ADC high byte data
            SETBIT( PORTG, PG1); // WR - High level
            CLEARBIT( PORTG, PG1); // WR - Low level

            // next ADC strobe
            CLEARBIT(PORTE, PE3);
            SETBIT(PORTE, PE3);
          }
        }
      }
      CLEARBIT( PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // Port C - HiZ
      DDRC = 0x00;
      CLEARBIT( PORTE, PE2); // Stop ADC
      ft245_write_rom_string_number(3); // Finish
      CLEARBIT( PORTD, PD7); // LED-1 low
      _delay_ms(100.);
      SETBIT( PORTB, PB4); // MEGA_K2 - high
      _delay_ms(100.);
      CLEARBIT( PORTB, PB4); // MEGA_K2 - low
//      TCNT3 = 0;
//      SETBIT( ETIFR, OCF3A);
//      SETBITS( TCCR3B, _BV(CS32) | _BV(CS30));
      code = 'N';
      break;
    case 'D': // ADC data
/*
      if (samples)
      {
    	uint8_t lb = PINA; // low bite
    	uint8_t hb = PINF; // high bite
        ft245_write_char(lb);
        ft245_write_char(hb);
      }
      else
      {
        PORTA = 0x00; // PORTA - HiZ
        PORTF = 0x00; // PORTF - HiZ
        CLEARBIT( PORTE, PE2); // Stop ADC
        ft245_write_rom_string_number(3); // Finish
      }
      code = 'N';
      break;
*/
    case 'T': // start timer
      TCNT3 = 0;
      SETBIT( ETIFR, OCF3A);
      SETBITS( TCCR3B, _BV(CS32) | _BV(CS30));
      ft245_write_char('T');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 't': // stop timer
      CLEARBITS( TCCR3B, _BV(CS32) | _BV(CS31) | _BV(CS30));
      ft245_write_char('t');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'E': // enable external start
      // Reset INT7 interrupt
      SETBIT( EIFR, INTF7);
      // INT7 interrupt enable
      SETBIT( EIMSK, INT7);
      ft245_write_char('E');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'e': // disable external start
      // INT7 interrupt disable
      CLEARBIT( EIMSK, INT7);
      ft245_write_char('e');
      ft245_write_rom_string_number(0); // OK
      code = 'N';
      break;
    case 'X':
      state = STATE_BEGIN;
      CLEARBIT( PORTB, PB4); // MEGA_K2 - low
      _delay_ms(50.);
      PORTA = 0xFF; // PORTA - input
      PORTF = 0xFF; // PORTF - input
      ft245_write_rom_string_number(2); // Start
      PORTC = 0x00; // Port C - Output
      DDRC = 0xFF;
   	  SETBIT( PORTE, PE2); // Start ADC
      SETBIT( PORTB, PB3); // MEGA_K1 - high

      // 100 ms timer delay
      TCNT2 = 0;
      SETBIT( TIFR, OCF2);
      SETBITS( TCCR2, _BV(CS22) | _BV(CS20));
      while (state < STATE_CHARGE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready

        loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
	    PORTC = PINA; // Write ADC low byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

  	    loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
  	    PORTC = PINF; // Write ADC high byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

        // next ADC strobe
	    CLEARBIT(PORTE, PE3);
  	    SETBIT(PORTE, PE3);
      }
  	  // Stop timer/counter-2
  	  CLEARBITS( TCCR2, _BV(CS22) | _BV(CS20));

   	  CLEARBIT( PORTB, PB3); // MEGA_K1 - low
   	  // 100 ms timer delay
      TCNT2 = 0;
      SETBIT( TIFR, OCF2);
      SETBITS( TCCR2, _BV(CS22) | _BV(CS20));
      while (state >= STATE_CHARGE && state < STATE_IDLE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready

        loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
	    PORTC = PINA; // Write ADC low byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

  	    loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
  	    PORTC = PINF; // Write ADC high byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

        // next ADC strobe
	    CLEARBIT(PORTE, PE3);
  	    SETBIT(PORTE, PE3);
      }
  	  // Stop timer/counter-2
  	  CLEARBITS( TCCR2, _BV(CS22) | _BV(CS20));

      SETBIT( PORTB, PB4); // MEGA_K2 - high
      // 100 ms timer delay
      TCNT2 = 0;
      SETBIT( TIFR, OCF2);
      SETBITS( TCCR2, _BV(CS22) | _BV(CS20));
      while (state >= STATE_IDLE && state < STATE_DISCHARGE)
      {
        loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready

        loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
	    PORTC = PINA; // Write ADC low byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

  	    loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
  	    PORTC = PINF; // Write ADC high byte data
  	    SETBIT( PORTG, PG1); // WR - High level
  	    CLEARBIT( PORTG, PG1); // WR - Low level

        // next ADC strobe
	    CLEARBIT(PORTE, PE3);
  	    SETBIT(PORTE, PE3);
      }
      CLEARBIT( PORTB, PB4); // MEGA_K2 - low

  	  // Stop timer/counter-2
  	  CLEARBITS( TCCR2, _BV(CS22) | _BV(CS20));
      SETBIT( PORTD, PD5); // LED-0 high
      for (uint8_t i = 0; i < 100; ++i)
      {
        for (uint8_t j = 0; j < 100; ++j)
        {
          for (uint8_t k = 0; k < 10; ++k)
          {
            loop_until_bit_is_set(PINE, PINE5); // wait for ADC data is ready

            loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
	        PORTC = PINA; // Write ADC low byte data
    	    SETBIT( PORTG, PG1); // WR - High level
    	    CLEARBIT( PORTG, PG1); // WR - Low level

    	    loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
    	    PORTC = PINF; // Write ADC high byte data
    	    SETBIT( PORTG, PG1); // WR - High level
    	    CLEARBIT( PORTG, PG1); // WR - Low level

            // next ADC strobe
	        CLEARBIT(PORTE, PE3);
    	    SETBIT(PORTE, PE3);
    	  }
    	}
      }
      state = STATE_BEGIN;
      CLEARBIT( PORTD, PD5); // LED-0 low
      PORTA = 0x00; // PORTA - HiZ
      PORTF = 0x00; // PORTF - HiZ
      PORTC = 0x00; // Port C - HiZ
      DDRC = 0x00;
      CLEARBIT( PORTE, PE2); // Stop ADC
      CLEARBIT( PORTD, PD7); // LED-1 low
      ft245_write_rom_string_number(3); // Finish
      code = 'N';
      break;
    case 'N':
    default:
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

  SETBIT( DDRE, DDE2); // PE2 - output, low, ADC start signal
  SETBIT( DDRE, DDE3); // PE3 - output
  SETBIT( PORTE, PE3); // PE3 - high

  SETBIT( DDRB, DDB3); // PB3 - output, low, MEGA_K1
  SETBIT( DDRB, DDB4); // PB4 - output, low, MEGA_K2

  SETBIT( DDRG, DDG1); // PG1 - output, WR strobe signal of FT245B
  CLEARBIT( PORTG, PG1); // PG1 - low

  SETBIT( DDRG, DDG0); // PG0 - output, RD# strobe signal of FT245B
  SETBIT( PORTG, PG0); // PG0 - high

  SETBIT( PORTG, PG2); // PG2 - input, TXE# of FT245B
  SETBIT( PORTE, PE6); // PE6 - input, INT6, RXF# of FT245B

  SETBIT( PORTE, PE5); // PE5 - input, INT5, ADC data is ready
  SETBIT( PORTE, PE7); // PE7 - input, INT7, NCU (extraction cycle begins)

  SETBIT( DDRD, DDD5); // PD5 - output, LED-0
  SETBIT( DDRD, DDD7); // PD7 - output, LED-1

  // initialize timer/counter-2
  // TCNT2 = 0;
  // initialize compare value
  OCR2 = (uint8_t)CALC_VALUE(PRESCALER,31); // 32.2 ms
  // enable timer/counter-2 CTC mode, 1024 prescaler
//  SETBITS( TCCR2, _BV(WGM21) | _BV(CS22) | _BV(CS20));
  SETBIT( TCCR2, WGM21);
  // enable timer/counter-2 Output Compare A Match Interrupt
  SETBIT( TIMSK, OCIE2);
  // reset timer/counter-2 Output Compare A Match Interrupt
  SETBIT( TIFR, OCF2);

  // initialize timer/counter-3
  // TCNT3 = 0;
  // initialize compare value
  OCR3A = (uint16_t)VALUE; // 0.25 Hz
  // enable timer/counter-3 CTC mode, 1024 prescaler
//  SETBITS( TCCR3B, _BV(WGM32) | _BV(CS32) | _BV(CS30));
  SETBIT( TCCR3B, WGM32);
  // enable Output Compare A Match Interrupt
  SETBIT( ETIMSK, OCIE3A);
  // reset Output Compare A Match Interrupt
  SETBIT( ETIFR, OCF3A);

  // Analog Comparator: Off
  SETBIT( ACSR, ACD);

  // External interrupt INT5, INT6, INT7
  // INT6, INT7 falling edge interrupt
  // INT5 rising edge interrupt
//  SETBITS( EICRB, _BV(ISC51) | _BV(ISC50) | _BV(ISC61) | _BV(ISC71));
  SETBITS( EICRB, _BV(ISC61) | _BV(ISC71));
  // Reset interrupts
//  SETBITS( EIFR, _BV(INTF5) | _BV(INTF6) | _BV(INTF7));
  SETBITS( EIFR, _BV(INTF6) | _BV(INTF7));
  // INT5, INT6, INT7 interrupt enable
//  SETBITS( EIMSK, _BV(INT5) | _BV(INT6) | _BV(INT7));
  SETBITS( EIMSK, _BV(INT6) | _BV(INT7));

  // Global interrupts enabled
  sei();
}

void ft245_write_char(uint8_t c)
{
  PORTC = 0x00; // Port C - Output
  DDRC = 0xFF;

  loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
  PORTC = c; // Write data
  SETBIT( PORTG, PG1); // WR - High level
//  _delay_us(0.07); // T7+T9 time FT245 FIFO write cycle
  CLEARBIT( PORTG, PG1); // WR - Low level
//  _delay_us(0.05); // T8 time FT245 FIFO write cycle

  PORTC = 0x00; // Port C - HiZ
  DDRC = 0x00;
}

void ft245_write_rom_string_number(uint8_t num)
{
  PGM_P str = (PGM_P)pgm_read_word(strings + num);
  ft245_write_rom_string(str);
}

void ft245_write_rom_string(PGM_P str)
{
  PORTC = 0x00; // Port C - Output
  DDRC = 0xFF;

  for (char c = pgm_read_byte(str); c; ++str, c = pgm_read_byte(str))
  {
    loop_until_bit_is_clear( PING, PING2); // Wait TXE# ready to write
    PORTC = c; // Write data
    SETBIT( PORTG, PG1); // WR - High level
//    _delay_us(0.07); // T7+T9 time FT245 FIFO write cycle
    CLEARBIT( PORTG, PG1); // WR - Low level
//    _delay_us(0.05); // T8 time FT245 FIFO write cycle
  }

  PORTC = 0x00; // Port C - HiZ
  DDRC = 0x00;
}

