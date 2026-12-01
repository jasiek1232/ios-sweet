/* miami's vibration motor: the awinic haptic driver on the audio I2C bus; see haptic.c */
#ifndef HAPTIC_H
#define HAPTIC_H

int haptic_init(int verbose);	/* reset, chip id, setup; 0 = an AW8622x that can play, -1 otherwise */
int haptic_on(unsigned level);	/* start the motor (CONT mode: its own resonance); level 1..255 of the DT's strength */
int haptic_level(unsigned level);	/* change the strength while it runs */
int haptic_off(void);		/* stop it, back to standby */
int haptic_test(unsigned ms, unsigned level);	/* adspd haptic [MS] [LEVEL]: init with a report, then MS of vibration */

#endif
