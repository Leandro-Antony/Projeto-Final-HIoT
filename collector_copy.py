import serial
import psutil
import platform
import subprocess
import os
import csv
import glob
import json
import time
import requests
import paho.mqtt.client as mqtt

from serial.tools import list_ports
from gpu_identification import initialize_gpu

# ==============================================================================
# CONFIGURAÇÕES ADAFRUIT IO E PARÂMETROS DE OPERAÇÃO
# ==============================================================================
try:
    with open("secrets.json", "r", encoding="utf-8") as f:
        secrets = json.load(f)
except FileNotFoundError:
    raise FileNotFoundError("Arquivo 'secrets.json' não encontrado na raiz do projeto.")

AIO_BROKER = "io.adafruit.com"
AIO_PORT = 1883
AIO_USER = secrets["AIO_USER"]
AIO_KEY = secrets["AIO_KEY"]

AIO_POWER_FEED = "power"

# Cadências calculadas para respeitar o teto de 30 msgs/min do plano gratuito:
# - 5 feeds da Dashboard: 25 msgs/min (5 feeds a cada 12s) -> Total = 25 msgs/min
INTERVALO_DASHBOARD_AIO = 15

USAR_SERIAL_OPCIONAL = False  # True apenas se quiser enviar via USB em paralelo
MODO_SIMULACAO = False        # True para simular subida de temperatura na bancada

TEMP_ATENCAO = 70.0
TEMP_CRITICA = 85.0
# ==============================================================================

os_name = platform.system()

valor_power_dashboard = 0

def parse_metric(value):
    try:
        return float(value.strip())
    except (ValueError, AttributeError):
        return None


def read_sysfs(path):
    try:
        with open(path, "r") as file:
            return float(file.read().strip())
    except (FileNotFoundError, ValueError, PermissionError):
        return None


def get_gpu_nvidia(selected_gpu):
    if selected_gpu is None or selected_gpu["Vendor"] != "NVIDIA":
        return None

    try:
        result = subprocess.run(
            [
                "nvidia-smi",
                "--query-gpu=index,name,utilization.gpu,temperature.gpu,memory.used,memory.total",
                "--format=csv,noheader,nounits"
            ],
            capture_output=True,
            text=True,
            check=True
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        return None

    selected_name = selected_gpu["Name"].strip().casefold()
    rows = csv.reader(result.stdout.splitlines())

    for row in rows:
        if len(row) != 6:
            continue

        index, name, usage, temperature, memory_used, memory_total = [
            value.strip() for value in row
        ]

        if name.casefold() != selected_name:
            continue

        return {
            "Name": name,
            "Index": int(index),
            "Usage": parse_metric(usage),
            "Temperature": parse_metric(temperature),
            "MemoryUsed": parse_metric(memory_used),
            "MemoryTotal": parse_metric(memory_total)
        }

    return None


def initialize_amd_monitor(selected_gpu):
    if selected_gpu is None or selected_gpu["Vendor"] != "AMD":
        return None

    helper = None
    try:
        from adlx import ADLX

        helper = ADLX.ADLXHelper()
        result = helper.Initialize()

        if result != ADLX.ADLX_RESULT.ADLX_OK:
            return None

        system = helper.GetSystemServices()
        monitoring = system.GetPerformanceMonitoringServices()
        selected_name = selected_gpu["Name"].strip().casefold()

        for gpu in system.GetGPUs():
            if gpu.Name().strip().casefold() == selected_name:
                return helper, monitoring, gpu

        helper.Terminate()
    except Exception as error:
        print(f"Erro ao inicializar ADLX: {error}")
        if helper is not None:
            try:
                helper.Terminate()
            except Exception:
                pass

    return None


def get_gpu_amd_windows(amd_monitor):
    if amd_monitor is None:
        return None

    helper, monitoring, gpu = amd_monitor
    try:
        metrics = monitoring.GetCurrentGPUMetrics(gpu)
        return {
            "Name": gpu.Name(),
            "Usage": metrics.GPUUsage(),
            "Temperature": metrics.GPUTemperature(),
            "MemoryUsed": metrics.GPUVRAM(),
            "MemoryTotal": None
        }
    except Exception:
        return None


def get_gpu_amd_linux(selected_gpu):
    if selected_gpu is None or selected_gpu["Vendor"] != "AMD":
        return None

    device_path = f"/sys/class/drm/{selected_gpu['Name']}/device"
    vendor_path = f"{device_path}/vendor"

    try:
        with open(vendor_path, "r") as file:
            vendor = file.read().strip().lower()
    except (FileNotFoundError, PermissionError):
        return None

    if vendor != "0x1002":
        return None

    usage = read_sysfs(f"{device_path}/gpu_busy_percent")
    memory_used = read_sysfs(f"{device_path}/mem_info_vram_used")
    memory_total = read_sysfs(f"{device_path}/mem_info_vram_total")

    temperature = None
    temp_files = glob.glob(f"{device_path}/hwmon/hwmon*/temp*_input")

    for path in temp_files:
        temperature = read_sysfs(path)
        if temperature is not None:
            temperature /= 1000
            break

    return {
        "Name": selected_gpu["Name"],
        "Usage": usage,
        "Temperature": temperature,
        "MemoryUsed": memory_used / 1048576 if memory_used is not None else None,
        "MemoryTotal": memory_total / 1048576 if memory_total is not None else None
    }


def get_cpu_temp():
    if os_name == "Windows":
        try:
            resp = requests.get("http://localhost:8085/data.json", timeout=0.4).json()

            def buscar_temp(no):
                texto = no.get("Text", "")
                if "CPU Package" in texto or "Core (Tctl/Tdie)" in texto:
                    valor = no.get("Value", "")
                    if "°C" in valor:
                        return float(valor.replace(" °C", "").replace(",", "."))
                for filho in no.get("Children", []):
                    res = buscar_temp(filho)
                    if res is not None:
                        return res
                return None

            return buscar_temp(resp)
        except Exception:
            return None

    elif os_name == "Linux":
        hwmon_paths = glob.glob("/sys/class/hwmon/hwmon*")
        for path in hwmon_paths:
            try:
                with open(f"{path}/name", "r") as file:
                    sensor = file.read().strip()

                if sensor == "k10temp":
                    preferred_labels = ["Tctl", "Tdie"]
                elif sensor == "coretemp":
                    preferred_labels = ["Package id 0"]
                else:
                    continue

                label_paths = glob.glob(f"{path}/temp*_label")
                for preferred in preferred_labels:
                    for label_path in label_paths:
                        with open(label_path, "r") as file:
                            label = file.read().strip()
                        if label == preferred:
                            sensor_number = label_path.split("temp")[-1].split("_")[0]
                            temperature = read_sysfs(f"{path}/temp{sensor_number}_input")
                            if temperature is not None:
                                return temperature / 1000
            except (FileNotFoundError, PermissionError):
                continue

    return None


def get_esp_port():
    supported = [
        (0x0403, 0x6001, "A5069RR4"),
        (0x1A86, 0x55D4, "5767089618"),
        (0x10C4, 0xEA60, "0001")
    ]
    for port in list_ports.comports():
        for vid, pid, serial_number in supported:
            if port.vid == vid and port.pid == pid and port.serial_number == serial_number:
                print(f"ESP32 PORT: {port.device}")
                return port.device
    return None


def calcular_nivel(cpu_temp, gpu_temp):
    temperaturas = [t for t in (cpu_temp, gpu_temp) if t is not None]
    if not temperaturas:
        return "NORMAL"
    maior = max(temperaturas)
    if maior >= TEMP_CRITICA:
        return "CRITICO"
    elif maior >= TEMP_ATENCAO:
        return "ATENCAO"
    return "NORMAL"

def criar_cliente_mqtt(client_id):
    if hasattr(mqtt, "CallbackAPIVersion"):
        return mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=client_id)
    return mqtt.Client(client_id=client_id)

def ao_conectar(client, userdata, flags, reason_code, properties=None):
    print(f"[MQTT] Callback de conexão executado. Código: {reason_code}")

    if reason_code == 0:
        print("[MQTT] Conexão estabelecida com sucesso!")

        topico = f"{AIO_USER}/feeds/{AIO_POWER_FEED}"

        resultado, mid = client.subscribe(topico)

        if resultado == mqtt.MQTT_ERR_SUCCESS:
            print(f"[MQTT] Inscrição solicitada: {topico}")
        else:
            print(f"[MQTT] Erro ao solicitar inscrição: {resultado}")

    else:
        print(f"[MQTT] Falha na conexão: {reason_code}")


def ao_receber_mensagem(client, userdata, msg):
    global valor_power_dashboard

    valor = msg.payload.decode("utf-8").strip()

    if valor not in ("0", "1"):
        print(f"[MQTT] Comando inválido: {valor}")
        return

    valor_power_dashboard = int(valor)

    print(f"[MQTT] Comando recebido: {valor_power_dashboard}")


def conectar_adafruit():
    try:
        client = criar_cliente_mqtt("hub_termico_pc_aio")

        client.username_pw_set(AIO_USER, AIO_KEY)

        client.on_connect = ao_conectar
        client.on_message = ao_receber_mensagem

        client.connect(AIO_BROKER, AIO_PORT, 60)
        client.loop_start()

        print("[MQTT] Cliente iniciado.")

        return client

    except Exception as e:
        print(f"[ERRO] Falha ao conectar na Adafruit IO: {e}")
        return None


# ==============================================================================
# INICIALIZAÇÃO
# ==============================================================================
selected_gpu = initialize_gpu()
amd_monitor = None

if selected_gpu is not None and selected_gpu["Vendor"] == "AMD" and os_name == "Windows":
    amd_monitor = initialize_amd_monitor(selected_gpu)

client_aio = conectar_adafruit()

esp = None
if USAR_SERIAL_OPCIONAL:
    esp_port = get_esp_port()
    if esp_port is not None:
        esp = serial.Serial(port=esp_port, baudrate=115200, timeout=1)

try:
    live_sign = True
    ultimo_envio_telemetria = 0
    ultimo_envio_dashboard = 0
    temp_simulada = 45.0

    while True:
        ram = psutil.virtual_memory()
        cpu_usage = psutil.cpu_percent(interval=1)

        if MODO_SIMULACAO:
            temp_simulada = temp_simulada + 3.0 if temp_simulada < 92.0 else 45.0
            cpu_temp = temp_simulada
            gpu_data = {
                "Usage": min(100.0, max(10.0, (temp_simulada - 40.0) * 1.8)),
                "Temperature": temp_simulada - 2.0,
                "MemoryUsed": 4096.0,
                "MemoryTotal": 8192.0
            }
        else:
            cpu_temp = get_cpu_temp()
            gpu_data = None
            if selected_gpu is not None:
                if selected_gpu["Vendor"] == "NVIDIA":
                    gpu_data = get_gpu_nvidia(selected_gpu)
                elif selected_gpu["Vendor"] == "AMD":
                    if os_name == "Windows":
                        gpu_data = get_gpu_amd_windows(amd_monitor)
                    elif os_name == "Linux":
                        gpu_data = get_gpu_amd_linux(selected_gpu)

        gpu_temp = gpu_data["Temperature"] if gpu_data else None
        gpu_usage = gpu_data["Usage"] if gpu_data else None
        nivel = calcular_nivel(cpu_temp, gpu_temp)
        live_sign = not live_sign

        data = {
            "cpu_usage": cpu_usage,
            "cpu_temp": cpu_temp,
            "ram_usage": ram.percent,
            "ram_used": ram.used,
            "ram_total": ram.total,
            "gpu_usage": gpu_usage,
            "gpu_temp": gpu_temp,
            "gpu_memory_used": gpu_data["MemoryUsed"] if gpu_data else None,
            "gpu_memory_total": gpu_data["MemoryTotal"] if gpu_data else None,
            "nivel": nivel,
            "live_sign": live_sign
        }

        message = json.dumps(data)
        agora = time.time()

        # 1. Verificar se o usuário apertou o botão Power do dashboard Adafruit
        

        # 2. Envia os valores individuais para os 5 gráficos da Dashboard a cada 12s
        status_dash = f"Aguardando ({max(0, int(INTERVALO_DASHBOARD_AIO - (agora - ultimo_envio_dashboard)))}s)"
        if client_aio is not None and (agora - ultimo_envio_dashboard >= INTERVALO_DASHBOARD_AIO):
            feeds = {
                "cpu-temp": cpu_temp,
                "gpu-temp": gpu_temp,
                "cpu-uso": cpu_usage,
                "gpu-uso": gpu_usage,
                "ram-uso": ram.percent,
                "live-sign": live_sign
            }
            for slug, valor in feeds.items():
                if valor is not None:
                    client_aio.publish(f"{AIO_USER}/feeds/{slug}", round(float(valor), 1))
            ultimo_envio_dashboard = agora
            status_dash = "5 feeds atualizados!"

        # 3. Envio opcional via USB Serial
        if esp is not None:
            esp.write((message + "\n").encode("utf-8"))

        os.system("cls||clear")
        print("=============================================")
        print(f"Dashboard    : {status_dash}")
        print(f"Nível Alerta : {nivel} {'[SIMULAÇÃO]' if MODO_SIMULACAO else ''}")
        print("---------------------------------------------")
        print(f"Uso da CPU   : {cpu_usage:.1f}%")
        print(f"Temp. CPU    : {f'{cpu_temp:.1f} °C' if cpu_temp is not None else 'Indisponível'}")
        print(f"Uso da RAM   : {ram.percent:.1f}% ({ram.used / 1073741824:.2f} / {ram.total / 1073741824:.2f} GB)")
        print("---------------------------------------------")
        if selected_gpu is not None:    
            print(f"GPU          : {selected_gpu['Name']} ({selected_gpu['Vendor']})")
            if gpu_data is not None:
                print(f"Uso da GPU   : {f'{gpu_usage:.1f}%' if gpu_usage is not None else 'N/A'}")
                print(f"Temp. GPU    : {f'{gpu_temp:.1f} °C' if gpu_temp is not None else 'N/A'}")
            else:
                print("Não foi possível coletar os dados da GPU.")
        print("---------------------------------------------")
        print(f"[MQTT] Valor recebido (1 - Relé aperta power): {valor_power_dashboard}")
        print("=============================================")

except KeyboardInterrupt:
    print("\nMonitor encerrado.")

finally:
    if client_aio is not None:
        client_aio.loop_stop()
        client_aio.disconnect()
    if esp is not None:
        esp.close()
    if amd_monitor is not None:
        try:
            amd_monitor[0].Terminate()
        except Exception:
            pass
