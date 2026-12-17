;;; Copyright 2026 by Frobenius Norm LLC 2026-12-16 17:10:00
;;; Free for non-commercial use. Commercial use requires a license.
;;; Pin map for the Waveshare ESP32-S3-ETH (W5500 Ethernet, camera connector, SD slot).
;;; Shipped to the device as Pins.scm by this target's manifest.
;;;
;;; Every pin is from the assignment table on the vendor's schematic.  GPIO 33-37 reach the header
;;; but carry the octal PSRAM: do not use them.  Free for an application: 0 (BOOT), 16, 17.

(define Pins
  (alist->dict '(
		 (pin-BOOT       . 0)

		 (pin-eth-rst    . 9)
		 (pin-eth-int    . 10)
		 (pin-eth-mosi   . 11)
		 (pin-eth-miso   . 12)
		 (pin-eth-sclk   . 13)
		 (pin-eth-cs     . 14)

		 (pin-cam-power  . 8)	;LOW turns the camera on; camera-init does it
		 (pin-cam-xclk   . 3)
		 (pin-cam-vsync  . 1)
		 (pin-cam-href   . 2)
		 (pin-cam-pclk   . 39)
		 (pin-cam-sda    . 48)
		 (pin-cam-scl    . 47)
		 (pins-cam-data  . (41 45 46 42 40 38 15 18))	;D0..D7

		 (pin-sd-cs      . 4)
		 (pin-sd-miso    . 5)
		 (pin-sd-mosi    . 6)
		 (pin-sd-sclk    . 7)

		 (pin-gpio16     . 16)
		 (pin-gpio17     . 17)
		 (pin-RGBLED     . 21)
		 (pin-U0TXD      . 43)
		 (pin-U0RXD      . 44)
		 )
	       )
  )

