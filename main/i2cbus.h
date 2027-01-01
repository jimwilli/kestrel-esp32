/* The I2C bus shared by the display and the pressure sensor. */
#ifndef I2CBUS_H
#define I2CBUS_H

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"

/* Creates the bus once (later calls return the same one). NULL if the
 * board has no I2C bus configured or it could not be set up. */
i2c_master_bus_handle_t i2cbus_get(void);

/* A device at addr on the bus, or NULL if nothing answers there. */
i2c_master_dev_handle_t i2cbus_device(uint8_t addr);

#endif
