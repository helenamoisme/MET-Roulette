# MET Roulette

I built MET Roulette to make discovering art from The Metropolitan Museum of Art feel like spinning a physical dial. Press either button to draw a random object from [The Met Collection API](https://metmuseum.github.io/). The ESP32 displays the artwork and uses its catalog metadata to classify it. A servo-driven pointer moves to its category on the 3D-printed stand.

The dial has seven categories: Textiles, Furniture, Jewelry, Paintings, Ceramics, Sculpture, and Others. Others includes photographs, metalwork, arms and armor, and more.

![MET Roulette in use. The display shows artwork while the physical pointer moves to its category.](assets/met-roulette-demo.gif)

## Materials

- LILYGO TTGO T-Display ESP32 with its built-in screen and two buttons
- USB-C data cable
- SG90 servo motor and three male-to-female jumper wires
- Access to a 3D printer

## Build and run

1. **Print.** Print the [stand](cad/stand.stl) and [pointer](cad/pointer-16-5mm.stl) in millimeters. Mine took about 1 hour 15 minutes and 2 minutes, respectively. The small raised labels may print blurry.
2. **Wire.** Connect the servo signal to **GPIO 25** and ground to **GND**. My prototype used the board’s **3V** pin for servo power. For a standard [SG90 rated at 4.8 V](https://towerpro.com.tw/product/sg90-analog/), use a regulated supply with a shared ground.
3. **Upload.** Connect the ESP32 by USB-C. In Arduino IDE, install **esp32 by Espressif Systems**, ArduinoJson, ESP32Servo, TFT_eSPI, and TJpg_Decoder. Select TFT_eSPI’s `Setup25_TTGO_T_Display.h`, open [`MetArtRoulette.ino`](MetArtRoulette/MetArtRoulette.ino), enter your Wi-Fi details, and upload to **ESP32 Dev Module**.
4. **Play.** Seat the board and servo in the stand. Align the pointer with **Paintings** at startup, then press either button to see the next artwork.

[Original Onshape assembly export](cad/reference/onshape-assembly.stl)
