// Don't let the ESP32 core approve new firmware at boot: setup() in grad_display.ino does it
// once a screen refresh works, so firmware that crashes or hangs gets rolled back.
// (In its own .cpp file because Arduino's automatic prototypes for .ino files clash with it.)
extern "C" bool verifyRollbackLater() { return true; }
