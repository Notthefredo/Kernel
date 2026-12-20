# vmsd

Driver WDM (x64) en un solo archivo C.

## Estructura

```
vmsd/
├── src/vmsd.c            árbol actual, compila tal cual
├── patches/base.c        esqueleto inicial
├── patches/NN-*.patch    cadena incremental (base.c + 01..16 = src/vmsd.c)
└── tools/apply-patches.ps1
```

## Requisitos

- Visual Studio 2022 con "Desktop development with C++".
- WDK 10.0.22621.
- Target x64, C, WDM, `ntoskrnl.lib`.

## Build

1. Proyecto "Kernel Mode Driver (WDM)", x64, vacío.
2. Agregar `src/vmsd.c`.
3. Release x64, `/W4`.

## Reconstruir el árbol

```powershell
.\tools\apply-patches.ps1 -Out .\build\vmsd.c
```

Aplica `patches/base.c` + `01`..`16` con `git apply -p1` y deja el resultado en `-Out`.

## Convenciones

- Comentarios en español.
- `// VERIFICAR` marca lo que depende del entorno o no se pudo probar.
