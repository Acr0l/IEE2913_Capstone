# MASTER — presentación final (keynote)

Sistema único de las láminas. Sale de la receta anclada **apple-hig** (Apple Human Interface / láminas de keynote),
en su variante sobre negro: la receta reserva el fondo `#000000` para "momentos de película", y una keynote
proyectada en sala oscura lo es de principio a fin.

**Para quién:** jurado del capstone IEE2913 (profesores y ayudantes).
**Dónde vive:** proyector 16:9, láminas de 1920 × 1080 px exportadas como PNG.
**Qué debe sentir:** pulcro · cinematográfico · preciso.

## Paleta (restringida: no se agrega un color más)

| Rol | Valor | Uso |
|---|---|---|
| Fondo | `#000000` | Toda lámina |
| Tinta | `#F5F5F7` | Titulares, cifras |
| Texto atenuado | `#86868B` | Bajadas, pies, rótulos |
| Superficie | `#1D1D1F` | Marcos de imagen o de espacio reservado |
| Filete | `#424245` | Divisores de 1 px, nunca más gruesos |
| Acento | `#2997FF` | Una sola cosa por lámina, como mucho |

Adaptación declarada: el acento de la receta es `#0071E3`, pensado para fondo blanco; sobre negro no alcanza 4,5:1.
Se usa `#2997FF`, el azul de sistema de Apple para fondos oscuros.

### Parejas legales (`check_contrast.py --matrix`)

- **Texto** (≥ 4,5:1): tinta/fondo 19,29 · tinta/superficie 15,46 · acento/fondo 6,96 · atenuado/fondo 5,80 ·
  acento/superficie 5,58 · atenuado/superficie 4,65.
- **Solo texto grande o íconos** (≥ 3,0:1): tinta/atenuado 3,33.
- **Decorativo** (< 3,0:1): filete/fondo 2,10 y superficie/fondo 1,25. El filete nunca es lo único que comunica algo.

## Tipografía

**Inter Tight** (OFL, `final/assets/fonts/`), el reemplazo que nombra la receta cuando SF Pro no está disponible.

| Nivel | Peso | Tamaño | Interlínea | Tracking |
|---|---|---|---|---|
| Cifra héroe | 600 | 300–420 px | 0,9 | −0,04 em |
| Titular | 600 | 96–128 px | 1,05 | −0,03 em |
| Bajada | 400 | 44–52 px | 1,25 | −0,015 em |
| Cuerpo de lista | 400 | 36–40 px | 1,3 | −0,01 em |
| Pie y rótulo | 400 | 24–28 px | 1,35 | 0 |

Las unidades de una cifra van en peso menor y tamaño reducido (`27` grande, `%` chico). Cifras tabulares en listas.
Tamaño mínimo 24 px: debajo de eso no se lee desde el fondo de la sala.

## Espaciado

Escala 4 / 8 / 16 / 24 / 40 / 64 / 96 / 160. Margen de lámina 160 px a los lados y 120 px arriba y abajo.

## Forma, sombra y movimiento

- Radio: 12 (rótulos) / 18 (marcos) / 22 (paneles grandes).
- Sin sombras. La elevación sale del negro alrededor y del contraste.
- Sin degradados de fondo, brillos ni mallas. El único degradado permitido es el que ya trae la fotografía del producto.
- Las láminas son estáticas. Si se animan en el programa de presentación: disolvencia de 400–600 ms, sin rebotes.

## Movidas de firma

1. Una idea por lámina. Si hay dos, son dos láminas.
2. Una cifra enorme con su unidad chica y, debajo, una sola línea atenuada.
3. El producto, en una fotografía a sangre o centrada sobre negro, ocupando cerca del 40 % del cuadro.
4. Listas como filas separadas por filetes; nunca tarjetas ni grillas de recuadros.
5. Rótulo pequeño sobre el titular solo donde ordena una serie (las cifras verificadas), no en cada lámina.

## Evitar

- Texto en degradado, brillos, emoji, más de un acento por lámina.
- Tarjetas de características en grilla.
- Sustituir fotografía por formas de CSS: si falta una imagen real, se deja un marco rotulado "falta".

## Contenido

Las láminas del acto 2 siguen siempre la misma forma: **criterio del requisito en grande**, y debajo
`requisito · ensayo · valor medido`. Un valor que todavía no existe se escribe "por medir", nunca se inventa.
