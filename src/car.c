/* car - turns a copy of the unit's vehicle shared memory into car_t values.
 * Decoding as in 4nsf-devkit apps/cardata (verified on a unit) and docs/car/can-signals.md.
 * Platform-independent; platform_ce.c makes the copy. */
#include "car.h"

#include <string.h>

static unsigned bits(const uint8_t *data, unsigned start, unsigned length)
{
    unsigned value = 0, i;
    for (i = 0; i < length; i++)
        value |= ((data[(start + i) / 8] >> ((start + i) % 8)) & 1u) << i;
    return value;
}

void car_decode(const VwSharedMemory *m, car_t *c)
{
    memset(c, 0, sizeof *c);

    /* 0xF001: radio handshake. Until it is accepted the unit drops every other message. */
    c->docked = VW_BYTE_VALID(m->radioInit, 0);
    if (!c->docked)
        return;

    /* 0x575: bit 1 = ignition */
    if ((c->ignition_valid = VW_BYTE_VALID(m->bsg3, 0)))
        c->ignition = (m->bsg3.data[0] & 2) != 0;

    /* 0x35B: bytes 0..1 engine speed in 0.25 rpm; byte 2 coolant, 0.75 °C steps from -48 */
    if ((c->rpm_valid = VW_BYTE_VALID(m->gwMotor, 0) && VW_BYTE_VALID(m->gwMotor, 1)))
        c->rpm = (int)bits(m->gwMotor.data, 0, 16) / 4;
    if ((c->coolant_valid = VW_BYTE_VALID(m->gwMotor, 2)))
        c->coolant_c = m->gwMotor.data[2] * 3 / 4 - 48;

    /* 0x555: byte 0 oil temperature, 1 °C steps from -60 */
    if ((c->oil_valid = VW_BYTE_VALID(m->motor7, 0)))
        c->oil_c = m->motor7.data[0] - 60;

    /* 0x527: 15 bits from bit 9 = speed in 0.01 km/h; byte 3 outside temperature, 0.5 °C steps from -50 */
    if ((c->speed_valid = VW_BYTE_VALID(m->gwKombi, 1) && VW_BYTE_VALID(m->gwKombi, 2)))
        c->speed_tenths = (int)bits(m->gwKombi.data, 9, 15) / 10;
    if ((c->outside_valid = VW_BYTE_VALID(m->gwKombi, 3)))
        c->outside_tenths = m->gwKombi.data[3] * 5 - 500;

    /* 0x470: byte 1, one bit per door */
    if ((c->doors_valid = VW_BYTE_VALID(m->bsgKombi, 1)))
        c->doors = m->bsgKombi.data[1] & 0x3F;

    /* 0x629: consumption now (12 bits, tenths), range (14 bits from bit 16) */
    if ((c->now_valid = VW_BYTE_VALID(m->mfa1, 0) && VW_BYTE_VALID(m->mfa1, 2))) {
        c->consumption_now_tenths = (int)bits(m->mfa1.data, 0, 12);
        c->range_km = (int)bits(m->mfa1.data, 16, 14);
        c->cons_unit = (int)bits(m->mfa1.data, 12, 4);
        if (c->consumption_now_tenths >= 0xFFD) c->now_valid = 0;
    }

    /* 0x369, as stored by VwCom: d[3] gear now, d[4] recommended gear (docs/car/can-signals.md 3.3) */
    if ((c->gear_valid = VW_BYTE_VALID(m->gwAnt2, 3) && VW_BYTE_VALID(m->gwAnt2, 4))) {
        c->gear = m->gwAnt2.data[3];
        c->gear_rec = m->gwAnt2.data[4];
        if (c->gear > 9) c->gear_valid = 0;
        if (c->gear_rec > 9) c->gear_rec = 0;
    }

    /* 0x367, raw: 10 bits from bit 40 = longitudinal acceleration, 0.03125 m/s^2 from -16; 0 and 0x3FF invalid */
    if (VW_BYTE_VALID(m->gwAnt1, 5) && VW_BYTE_VALID(m->gwAnt1, 6)) {
        unsigned raw = bits(m->gwAnt1.data, 40, 10);
        if ((c->accel_valid = raw != 0 && raw != 0x3FF && !(m->gwAnt1.data[6] & 8)))
            c->accel_cms2 = (int)raw * 25 / 8 - 1600;
    }

    /* 0x62B: since start: average consumption, distance, minutes, average speed */
    if ((c->trip_valid = VW_BYTE_VALID(m->mfa2, 0) && VW_BYTE_VALID(m->mfa2, 4))) {
        c->consumption_avg_tenths = (int)bits(m->mfa2.data, 0, 12);
        c->trip_km = (int)bits(m->mfa2.data, 16, 14);
        c->trip_min = (int)bits(m->mfa2.data, 32, 14);
        c->trip_avg_speed = (int)bits(m->mfa2.data, 48, 14);
    }

    /* 0x621: bit 1 = low-fuel warning */
    if ((c->fuel_valid = VW_BYTE_VALID(m->kombiK1, 0)))
        c->low_fuel = (m->kombiK1.data[0] & 2) != 0;
}
