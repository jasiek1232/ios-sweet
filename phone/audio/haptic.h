/* miami's vibration motor: the awinic haptic driver on the audio I2C bus; see haptic.c */
#ifndef HAPTIC_H
#define HAPTIC_H

int haptic_init(int verbose);	/* reset, chip id, setup; 0 = an AW8622x that can play, -1 otherwise */
int haptic_on(void);		/* start the motor (CONT mode: drives at the motor's own resonance) */
int haptic_off(void);		/* stop it, back to standby */
int haptic_test(unsigned ms);	/* adspd haptic [MS]: init with a report, then MS of vibration (0: none) */

#endif
