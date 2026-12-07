import serial, time, sys
# Читает COM4 N секунд (с перезагрузкой платы) и пишет в файл по ходу — если USB отключат, записанное сохранится.
s = serial.Serial('COM4', 115200, timeout=0.2)
s.dtr = False; s.rts = True; time.sleep(0.1); s.rts = False  # reset
end = time.time() + float(sys.argv[1] if len(sys.argv) > 1 else 10)
with open(sys.argv[2], 'wb') as f:
    try:
        while time.time() < end:
            f.write(s.read(4096))
            f.flush()
    except serial.SerialException as e:
        f.write(f"\n[порт отключён: {e}]\n".encode())
try:
    s.close()
except Exception:
    pass
