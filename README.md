# IEE2913 — Diseño Eléctrico · Capstone

**Proyecto:** Holter cardiovascular y de presión arterial (no diagnóstico)
**Grupo:** _2_ · **Integrantes:** _Sebastián, Benjamín y Germán_ · **Semestre:** _2026-2_

Repositorio único del proyecto: documentación, hardware, firmware, software de
análisis y evidencia de ensayos. Todo lo que se presenta o se evalúa debe existir
aquí, versionado.

---

## 1. Estructura del repositorio

```
.
├── documentation/          Documentación formal del proyecto
│   ├── requisitos/         Documento LaTeX de requisitos y validación (fuente principal de verdad)
│   ├── bitacoras/          Bitácoras semanales obligatorias (BIT-1..BIT-4)
│   ├── decisiones/         ADR: registro de decisiones técnicas y sus alternativas
│   ├── presentaciones/     Slides de las presentaciones (PRE-1..PRE-6)
│   └── datasheets/         Hojas de datos de los componentes críticos usados
├── hardware/
│   ├── kicad/              Proyectos KiCad, uno por placa (p. ej. holter_main_v1/)
│   ├── librerias/          Símbolos, footprints y modelos 3D propios (.kicad_sym, .pretty)
│   ├── salidas_fabricacion/ Gerbers, BOM, pick&place y PDF por revisión (v1.0/, v1.1/, ...)
│   ├── simulaciones/       LTspice / ngspice / cálculos de filtros y etapas
│   └── mecanica/           Carcasa, brazalete, planos, STL
├── firmware/
│   ├── nodo_holter/        Firmware del dispositivo portátil (ESP32 / STM32)
│   ├── nodo_cuidador/      Firmware del nodo cuidador/familiar
│   └── comun/              Código compartido: protocolo, formatos de trama, utilidades
├── software/
│   ├── dashboard/          Dashboard local (MON-1, MON-2)
│   └── procesamiento_offline/ Scripts de filtrado, detección de picos y métricas (OFF-1..OFF-6)
├── ensayos/
│   ├── planes/             Protocolos de ensayo derivados del plan de validación
│   ├── datos/             Datos crudos medidos (CSV, capturas de osciloscopio)
│   ├── scripts/            Scripts que procesan esos datos y generan gráficos
│   └── informes/           Informe de cada ensayo con su criterio de aceptación y veredicto
└── gestion/
    ├── actas/              Actas de reunión con ayudantes y del equipo
    ├── planificacion/      Carta Gantt, hitos, asignación de responsables
    └── inventario/         Registro de material solicitado al laboratorio (LAB-3..LAB-6)
```

## 2. Convenciones

**Ramas.** `main` siempre compila y es lo que se presenta. Trabajo en ramas
`feat/<bloque>-<descripcion>` (p. ej. `feat/ecg-frontend-filtro`), integradas por
Pull Request con al menos una revisión de otro integrante.

**Commits.** Prefijo por área: `doc:`, `hw:`, `fw:`, `sw:`, `test:`, `admin:`.
Ejemplo: `hw: agrega protección de entrada al frontend de ECG`.

**Versionado de placas.** Cada revisión de PCB se congela en
`hardware/salidas_fabricacion/vX.Y/` junto con el commit hash desde el que se generó.
La PCB debe llevar serigrafiado grupo, bloque, versión y fecha (PCB-5).

**Identificadores.** Todo requisito, especificación y ensayo tiene ID único
(`ECG-1`, `SYS-03`, `VT-07`). Nunca se reutiliza ni se renumera un ID: si un
requisito muere, se marca como obsoleto pero se conserva.

**Datos de ensayo.** Nombrar `AAAAMMDD_VT-xx_<descripcion>.csv`. El dato crudo
nunca se edita a mano; toda limpieza ocurre en un script versionado.

## 3. Documento de requisitos

```powershell
cd documentation\requisitos
.\compilar.ps1              # genera main.pdf
.\compilar.ps1 -Check       # lista todo lo que falta completar en el documento
```

En Linux, macOS o Git Bash: `latexmk -pdf main.tex`. El documento también compila
tal cual en Overleaf (subir la carpeta `documentation/requisitos/` completa).

Ese documento es la referencia contra la cual se evalúa el proyecto. Antes de
cada entrega: actualizar la matriz de trazabilidad y el estado de cada requisito.
