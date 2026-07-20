#include "CST816D.h"

CST816D::CST816D(int8_t sda_pin, int8_t scl_pin, int8_t rst_pin, int8_t int_pin)
  : _sda(sda_pin), _scl(scl_pin), _rst(rst_pin), _int(int_pin) {}

void CST816D::begin(void) {
  if (_sda >= 0 && _scl >= 0) {
    Wire.begin(_sda, _scl);
  } else {
    Wire.begin();
  }
  if (_rst >= 0) {
    pinMode(_rst, OUTPUT);
    digitalWrite(_rst, LOW);
    delay(10);
    digitalWrite(_rst, HIGH);
    delay(300);
  }
  if (_int >= 0) {
    pinMode(_int, OUTPUT);
    digitalWrite(_int, HIGH);
    delay(1);
    digitalWrite(_int, LOW);
    delay(1);
  }
  i2c_write(0xFE, 0xFF);
}

bool CST816D::getTouch(uint16_t *x, uint16_t *y, uint8_t *gesture) {
  uint8_t data[4];
  uint8_t fingers = i2c_read(0x02);
  if (!fingers) {
    return false;
  }
  if (gesture) {
    *gesture = i2c_read(0x01);
    if (!(*gesture == 0x01 || *gesture == 0x02 || *gesture == 0x03 || *gesture == 0x04 || *gesture == 0x05 || *gesture == 0x0B || *gesture == 0x0C)) {
      *gesture = 0x00;
    }
  }
  if (i2c_read_continuous(0x03, data, 4) != 0) {
    return false;
  }
  *x = ((data[0] & 0x0F) << 8) | data[1];
  *y = ((data[2] & 0x0F) << 8) | data[3];
  return true;
}

uint8_t CST816D::i2c_read(uint8_t addr) {
  Wire.beginTransmission(I2C_ADDR_CST816D);
  Wire.write(addr);
  if (Wire.endTransmission(false) != 0) {
    return 1;
  }
  if (Wire.requestFrom(I2C_ADDR_CST816D, (uint8_t)1) != 1) {
    return 1;
  }
  return Wire.read();
}

uint8_t CST816D::i2c_read_continuous(uint8_t addr, uint8_t *data, uint32_t length) {
  Wire.beginTransmission(I2C_ADDR_CST816D);
  Wire.write(addr);
  if (Wire.endTransmission(false) != 0) {
    return 1;
  }
  if (Wire.requestFrom(I2C_ADDR_CST816D, (uint8_t)length) != length) {
    return 1;
  }
  for (uint32_t i = 0; i < length; i++) {
    data[i] = Wire.read();
  }
  return 0;
}

void CST816D::i2c_write(uint8_t addr, uint8_t data) {
  Wire.beginTransmission(I2C_ADDR_CST816D);
  Wire.write(addr);
  Wire.write(data);
  Wire.endTransmission();
}

uint8_t CST816D::i2c_write_continuous(uint8_t addr, const uint8_t *data, uint32_t length) {
  Wire.beginTransmission(I2C_ADDR_CST816D);
  Wire.write(addr);
  for (uint32_t i = 0; i < length; i++) {
    Wire.write(data[i]);
  }
  return Wire.endTransmission();
}
