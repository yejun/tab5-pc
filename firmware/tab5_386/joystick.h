// The Tab5 as the PC's joystick (src/t386_joy.h: the game port, 201h): tilting it moves the stick, touching the
// PC's picture presses the buttons (left half: the first, right half: the second; both at once with two fingers).
// The touchpad is off meanwhile. Settings panel "Joystick" (NVS "joy"), serial "joy".
//
// The stick's centre is how the Tab5 is held when the joystick is switched on, when the settings panel closes, and
// when three fingers touch the screen; g_joy_range degrees from there is the stick's end. The motion sensor (a
// BMI270 on the touch controller's I2C bus: g_i2c_lock) is started when the joystick is first switched on and put
// to sleep when it is switched off.
#pragma once

extern "C" {
extern volatile int t386_joy_on;
extern volatile uint8_t t386_joy_pos[2], t386_joy_btn;
extern volatile uint32_t t386_joy_reads, t386_joy_writes;
}

// The sensor's axes against the screen held wide: what points up reads +1 g. Measured: upright, x = -1 g (the
// screen's own "down" is the sensor's +x); lying face up, z = -1 g (+z goes into the screen). The sensor's axes are
// right-handed, so +y is the screen's left. JOY_RIGHT and JOY_OUT: the signs of y along the screen's right and of z
// out of its face.
static constexpr float JOY_RIGHT = -1, JOY_OUT = -1;

static bool g_joy_on = false, g_joy_centre = false;   // centre: the next sample is the stick's centre
static float g_joy_range = 25;                        // degrees of tilt to the stick's end
static float g_joy_a[3], g_joy_roll, g_joy_pitch, g_joy_roll0, g_joy_pitch0;
static bool g_joy_have = false;                       // g_joy_a holds a sample
static uint32_t g_joy_fail = 0;

static void joy_buttons(int b) { t386_joy_btn = b; }

static bool joy_set(bool on) {   // (the caller holds no lock)
  if (on == g_joy_on) return true;
  xSemaphoreTake(g_i2c_lock, portMAX_DELAY);
  const bool ok = on ? M5.Imu.begin(&M5.In_I2C, M5.getBoard()) : (M5.Imu.sleep(), true);
  xSemaphoreGive(g_i2c_lock);
  if (on && !ok) {
    Serial.println("joystick: the motion sensor did not answer");
    return false;
  }
  g_joy_on = on;
  g_joy_have = false;
  g_joy_centre = true;
  t386_joy_pos[0] = t386_joy_pos[1] = 128;
  t386_joy_btn = 0;
  t386_joy_on = on;
  return true;
}

static void joy_poll() {   // (from touch_poll, every TOUCH_POLL_MS)
  if (!g_joy_on) return;
  float a[3];
  xSemaphoreTake(g_i2c_lock, portMAX_DELAY);
  const bool ok = M5.Imu.getAccel(&a[0], &a[1], &a[2]);
  xSemaphoreGive(g_i2c_lock);
  if (!ok) {
    ++g_joy_fail;
    return;
  }
  for (int i = 0; i < 3; ++i) g_joy_a[i] = g_joy_have ? g_joy_a[i] + 0.25f * (a[i] - g_joy_a[i]) : a[i];
  g_joy_have = true;
  // "up" in the screen's frame: along its right edge, down its face, out of its face
  const float turn = g_rot == 3 ? -1 : 1;   // (docked in the keyboard the picture is the other way up)
  const float right = turn * JOY_RIGHT * g_joy_a[1], down = turn * g_joy_a[0], out = JOY_OUT * g_joy_a[2];
  g_joy_roll = atan2f(-right, sqrtf(down * down + out * out)) * 57.29578f;   // the right side lower: positive
  g_joy_pitch = atan2f(-down, out) * 57.29578f;   // lying flat 0, upright 90: the top edge towards you is positive
  if (g_joy_centre) {
    g_joy_centre = false;
    g_joy_roll0 = g_joy_roll;
    g_joy_pitch0 = g_joy_pitch;
  }
  float dp = g_joy_pitch - g_joy_pitch0;
  if (dp > 180) dp -= 360;
  if (dp < -180) dp += 360;
  const float x = (g_joy_roll - g_joy_roll0) / g_joy_range, y = dp / g_joy_range;
  t386_joy_pos[0] = (uint8_t)constrain((int)lroundf(128 + 127 * x), 0, 255);
  t386_joy_pos[1] = (uint8_t)constrain((int)lroundf(128 + 127 * y), 0, 255);
}

static void joy_report() {
  Serial.printf("joystick %s: x %d y %d buttons %d | tilt %.1f %.1f from %.1f %.1f, %.0f degrees to the end | "
                "sensor %.3f %.3f %.3f g, %u failed reads | port: %u reads, %u writes\n",
                g_joy_on ? "on" : "off", t386_joy_pos[0], t386_joy_pos[1], t386_joy_btn, g_joy_roll, g_joy_pitch,
                g_joy_roll0, g_joy_pitch0, g_joy_range, g_joy_a[0], g_joy_a[1], g_joy_a[2], (unsigned)g_joy_fail,
                (unsigned)t386_joy_reads, (unsigned)t386_joy_writes);
}
