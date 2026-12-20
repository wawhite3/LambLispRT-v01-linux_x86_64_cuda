;;; Copyright 2026 by Frobenius Norm LLC 2026-11-20 17:50:00
;;; Free for non-commercial use. Commercial use requires a license.
;;; Pin map for the Waveshare ESP32-S3-Touch-AMOLED-2.06 watch.
;;; Shipped to the device as Pins.scm by this target's manifest.
;;;
;;; EVERY PIN BELOW IS READ OFF THE VENDOR SCHEMATIC'S OWN ASSIGNMENT TABLE, page 1 of
;;; w3_pio/boards/docs/waveshare-esp32-watch-00/vendor/ESP32-S3-Touch-AMOLED-2.06_schematic.pdf
;;; (columns ESP32-S3 | LCD | USB | RTC | SD | ES8311 | QMI8658C | SYS | OUT).  Nothing here is
;;; inferred from a datasheet, a wiki or a sibling board -- the owner's rule, 2026-12-04: verify
;;; every pin with docs or measurements before depending on it.
;;;
;;; ONE I2C BUS CARRIES FOUR DEVICES AND THE EXPANSION HEADER.  The table shows GPIO14/GPIO15 as
;;; TP_SCL/TP_SDA, RTC_SCL/RTC_SDA, ESP32_SCL/ESP32_SDA (the QMI8658C column) and again in OUT.
;;; So the touch controller, the RTC, the IMU and anything on the header share it; a driver that
;;; holds the bus holds it for all of them.  `pins-i2c` is (SDA SCL) in that order -- I2C.scm takes
;;; `(car pins)` as SDA and `(cadr pins)` as SCL.
;;;
;;; WHAT THIS DOES NOT CLAIM.  The I2C ADDRESSES are still unverified: only the QMI8658C's is
;;; pinned, and only because the vendor firmware calls `qmi8658_init(..., QMI8658_ADDRESS_HIGH)`
;;; = 0x6B, which is the part's datasheet rather than a measurement on this unit.  I2C.scm runs
;;; `I2C.inventory` at load, so the board now answers that question itself at every boot.

(define Pins
  (alist->dict '(
		  (pin-BOOT       . 0)	   ; schematic KEYS block
		  ;; I2C -- touch (FT3168), RTC (PCF85063ATL), IMU (QMI8658C), expansion header
		  (pins-i2c       . (15 14))	   ; (SDA SCL) = GPIO15, GPIO14
		  (pin-imu-int    . 21)	   ; QMI_INT1 -- data-ready, so a loop need not poll
		  (pin-rtc-int    . 39)	   ; RTC_INT
		  (pin-touch-int  . 38)	   ; TP_INT
		  (pin-touch-rst  . 9)	   ; TP_RESET
		  ;; actuators
		  (pin-motor      . 18)	   ; MOTOR -> R12 -> Q1 (MMBT3904); also read off the ESP32 block
		  ;; microSD, SPI mode
		  (pins-sd        . (1 2 3))   ; (MOSI SCK MISO)
		  (pin-sd-cs      . 17)	   ; SDCS
		  ;; AMOLED on QSPI -- named for completeness; no driver loads from these yet
		  (pins-lcd-qspi  . (4 5 6 7)) ; QSPI_SIO0 SI1 SI2 SI3
		  (pin-lcd-sclk   . 11)	   ; QSPI_SCL
		  (pin-lcd-cs     . 12)
		  (pin-lcd-te     . 13)
		  (pin-lcd-rst    . 8)
		  ;; audio: ES8311 codec + ES7210 ADC on I2S; PA_CTRL gates the NS4150B amp
		  (pins-i2s       . (16 41 45 42 40)) ; (MCLK SCLK LRCK ASDOUT DSDIN)
		  (pin-pa-ctrl    . 46)
		  (pin-sys-out    . 10)	   ; SYS_OUT
		  )))
