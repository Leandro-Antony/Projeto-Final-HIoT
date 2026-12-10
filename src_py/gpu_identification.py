import os
import config

def identify_gpu_vendor(vendor_id):
    if vendor_id == "0x10de":
        manufacturer = "NVIDIA"
    elif vendor_id == "0x1002":
        manufacturer = "AMD"
    elif vendor_id == "0x8086":
        manufacturer = "Intel"
    else:
        manufacturer = "Unknown"

    return manufacturer

def get_gpu_linux():
    gpus = []
    drm_path = "/sys/class/drm"

    for card in os.listdir(drm_path):
        if not card.startswith("card"):
            continue
        if not card[4:].isdigit():
            continue

        device_path = os.path.join(drm_path, card, "device")

        vendor_path = os.path.join(device_path, "vendor")
        device_id_path = os.path.join(device_path, "device")

        if not os.path.exists(vendor_path) or not os.path.exists(device_id_path):
            continue

        with open(vendor_path, "r") as file:
            vendor = file.read().strip()

        with open(device_id_path, "r") as file:
            device_id = file.read().strip()

        manufacturer = identify_gpu_vendor(vendor)

        gpus.append({
            "Name": card,
            "Vendor": manufacturer,
            "DeviceID": device_id
        })

    return gpus


def get_gpu():
    return get_gpu_linux()

def initialize_gpu():
    gpus = get_gpu()
    label = "Vendor"

    conf = config.load_config()

    selected_gpu = None

    for gpu in gpus:
        if gpu["Vendor"] == conf["gpu"]["vendor"]:
            selected_gpu = gpu
            break

    if selected_gpu is None:

        if len(gpus) == 0:
            print("No GPU found...")

        elif len(gpus) == 1:
            selected_gpu = gpus[0]
            print(f"Your GPU is from {selected_gpu['Vendor']}")

        else:
            j = -1

            while j < 0 or j >= len(gpus):
                os.system("clear")

                print("GPUS found:")

                for i, gpu in enumerate(gpus, start=1):
                    print(f"{i}. {gpu['Vendor']} - {gpu['Name']}")

                try:
                    j = int(input("Choose GPU: ")) - 1
                except ValueError:
                    print("Invalid input")
                    input("Press Enter to continue...")

            selected_gpu = gpus[j]
            print(f"GPU Selected: {selected_gpu[label]}")

        if selected_gpu is not None:
            config.save_config({
                "gpu": {
                    "vendor": selected_gpu["Vendor"]
                }
            })

    if selected_gpu is not None:
        print(f"Using GPU: {selected_gpu['Name']}")

    return selected_gpu
