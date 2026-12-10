from serial.tools import list_ports

found = False
for port in list_ports.comports():
    if (port.vid == 0x0403 and port.pid == 0x6001 and port.serial_number == "A5069RR4"):
        print(f"porta: {port.device}")
        found = True
        break
if not found:
    print("not found")

