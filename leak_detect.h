#pragma once

// ===== DETECTOR DINÁMICO DE FUGAS =====
// Los umbrales se ajustaron con datos reales del sensor (mirar
// tests/test_leak_detect.cpp). Cuando el agua hace puente entre los
// contactos, la lectura MOJADA sube (3500 o más, con USB); SECA se
// queda baja (~1900-2500). Pero los dos niveles se mueven según la
// fuente de alimentación y donde está puesta la sonda. Por eso no se usa
// un umbral fijo, se usa una SUBIDA fuerte y sostenida sobre la mediana
// reciente en seco. La liberacion es al revés: una CAÍDA desde el techo
// mojado que se alcanzó. La mediana en seco se vuelve a armar después de
// cada liberación, porque el nivel seco después de una fuga no es el
// mismo que antes (la sonda queda un poco húmeda).
struct LeakDetector {
  static constexpr int kAbsWet       = 3600;  // lectura alta sostenida (2 muestras) = mojado
  static constexpr int kBigRise      = 800;   // subida que dispara la fuga con una sola muestra
  static constexpr int kSmallRise    = 650;   // subida que dispara después de 2 muestras seguidas
  static constexpr int kRecoverFall  = 300;   // caída bajo el techo mojado que libera la fuga
  static constexpr int kMedianWin    = 9;     // tamaño de la ventana para la mediana en seco
  static constexpr int kRearmSamples = 3;     // muestras después de la liberación donde no se dispara de nuevo

  int window[kMedianWin] = {};   // ventana circular con las últimas lecturas en seco
  int win_count = 0, win_pos = 0;
  int wet_ceiling = 0;   // valor más alto mientras hay fuga (para calcular la liberación)
  int rearm = 0;         // cuenta las muestras del "rearmado" después de liberar la fuga
  int small_rises = 0;   // subidas medianas seguidas (para el disparo con kSmallRise)
  int abs_run = 0;       // muestras seguidas arriba de kAbsWet (para el disparo absoluto)
  bool leak = false;     // estado ahora: true quiere decir que hay fuga

  // Función: pushDry. Agrega una muestra nueva a la ventana circular,
  // la que se usa para calcular la mediana en seco.
  // Parámetros: adc — la lectura cruda a guardar. Retorno: ninguno.
  void pushDry(int adc) {
    window[win_pos] = adc;
    win_pos = (win_pos + 1) % kMedianWin;
    if (win_count < kMedianWin) win_count++;
  }

  // Función: median. Calcula la mediana de todas las muestras que hay
  // ahora en la ventana.
  // Parámetros: ninguno. Retorno: el valor de la mediana (int).
  // Se usa un insertion sort en una copia local: la ventana es chiquita
  // (kMedianWin = 9), entonces el costo es casi nada, y no hace falta un
  // algoritmo más complicado para esto.
  int median() const {
    int n = win_count, tmp[kMedianWin];
    for (int i = 0; i < n; i++) tmp[i] = window[i];
    for (int i = 1; i < n; i++) {
      int v = tmp[i], j = i - 1;
      while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; j--; }
      tmp[j + 1] = v;
    }
    return tmp[n / 2];
  }

  // Función: update. Procesa una lectura nueva del sensor y actualiza
  // el estado de fuga.
  // Parámetros: adc — lectura cruda del ADC del sensor.
  // Retorno: bool — el estado de fuga actualizado (true = mojado, hay fuga).
  //
  // Cómo funciona, paso a paso:
  //  1) Si todavía no hay ninguna muestra guardada, se pone la primera
  //     lectura en la ventana y no se evalúa nada más todavía (no hay
  //     mediana de referencia para comparar).
  //  2) Con la fuga activa: se sigue el techo mojado (wet_ceiling), y la
  //     fuga se libera cuando la lectura baja de kAbsWet Y además baja
  //     más de kRecoverFall desde ese techo. Cuando se libera, se borra
  //     la ventana y se llena de nuevo con la lectura actual (el nivel
  //     seco después de la fuga puede ser distinto), y se pone el
  //     "rearm" para que la sonda todavía húmeda no dispare otra vez.
  //  3) Sin fuga: se calcula la subida (rise) contra la mediana en
  //     seco. La fuga se dispara si: una sola muestra sube mas que
  //     kBigRise, o hay 2 subidas seguidas más grandes que kSmallRise,
  //     o hay 2 muestras seguidas arriba del umbral absoluto kAbsWet —
  //     pero solo si no estamos en el periodo de "rearm" después de la
  //     liberación. Si no se dispara nada, la muestra entra a la
  //     ventana en seco (y el contador de rearm baja de a uno).
  bool update(int adc) {
    if (win_count == 0) {
      pushDry(adc);
      return leak;
    }
    if (leak) {
      if (adc > wet_ceiling) wet_ceiling = adc;
      if (adc <= kAbsWet && adc < wet_ceiling - kRecoverFall) {
        leak = false;
        win_count = 0;
        win_pos = 0;
        pushDry(adc);
        rearm = kRearmSamples;
        small_rises = 0;
        abs_run = 0;
      }
      return leak;
    }
    int rise = adc - median();
    small_rises = rise > kSmallRise ? small_rises + 1 : 0;
    abs_run = adc > kAbsWet ? abs_run + 1 : 0;
    if (rearm == 0 && (rise > kBigRise || small_rises >= 2 || abs_run >= 2)) {
      leak = true;
      wet_ceiling = adc;
    } else {
      pushDry(adc);
      if (rearm > 0) rearm--;
    }
    return leak;
  }
};
