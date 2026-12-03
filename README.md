# MET Roulette

I built MET Roulette to make discovering art from The Metropolitan Museum of Art feel like spinning a physical dial. Press either button to draw a random object from [The Met Collection API](https://metmuseum.github.io/). The ESP32 displays the artwork and uses its catalog metadata to classify it. A servo-driven pointer moves to its category on the 3D-printed stand.

The dial has seven categories: Textiles, Furniture, Jewelry, Paintings, Ceramics, Sculpture, and Others. Others covers objects outside the six named groups, such as photographs, metalwork, and arms and armor.

![MET Roulette in use. The display shows artwork while the physical pointer moves to its category.](assets/met-roulette-demo.gif)

## Materials

- LILYGO TTGO T-Display ESP32 with its built-in screen and two buttons
- USB-C data cable
- SG90 servo motor and three male-to-female jumper wires
- Access to a 3D printer

## Build and run

1. **Print the parts.** Download the [stand](cad/stand.stl) and [16.5 mm pointer](cad/pointer-16-5mm.stl). Import both STLs in millimeters and print them separately. On my printer, the stand took about 1 hour 15 minutes and the pointer about 2 minutes. The raised labels are small and may print blurry. The [original Onshape assembly export](cad/reference/onshape-assembly.stl) is included for reference.
2. **Wire the servo.** Connect signal to **GPIO 25** and ground to **GND** (labeled **G**). In my prototype, the servo power lead went to the board’s **3V** pin. The [TowerPro SG90 is rated for 4.8 V](https://towerpro.com.tw/product/sg90-analog/). For a reproducible build, power that servo from a regulated supply rated for it and connect the supply ground to ESP32 GND. Keep the ESP32 connected to your computer by USB-C.
3. **Upload the sketch.** Open [`MetArtRoulette270.ino`](MetArtRoulette270/MetArtRoulette270.ino) in Arduino IDE and keep the two header files in the same folder. Install the **esp32 by Espressif Systems** board package and the **ArduinoJson**, **ESP32Servo**, **TFT_eSPI**, and **TJpg_Decoder** libraries. In TFT_eSPI’s `User_Setup_Select.h`, disable the default setup include and enable `User_Setups/Setup25_TTGO_T_Display.h`. Set `SSID` and `WIFI_PASSWORD` to your Wi-Fi credentials, select **ESP32 Dev Module** and your USB port, then upload.
4. **Mount and play.** Fit the T-Display into the upper holder and the servo into the lower opening with its shaft facing out. Run the sketch once, then unplug USB and fit the pointer so it aims at **Paintings** at the startup position. Power it back on and check that the pointer clears the stand as it turns. Press either built-in button to show the next object and move the pointer to its category. To test individual positions, send `1`–`7` in the Arduino Serial Monitor at **115200 baud**.
