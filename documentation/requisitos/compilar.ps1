<#
    Compila el documento de requisitos y validación.
      .\compilar.ps1            -> genera main.pdf
      .\compilar.ps1 -Check     -> lista todo lo que falta completar
      .\compilar.ps1 -Clean     -> borra archivos auxiliares
    Requiere una distribución LaTeX (MiKTeX o TeX Live) con latexmk en el PATH.
#>
param([switch]$Check, [switch]$Clean)

if ($Check) {
    Select-String -Path "secciones\*.tex","datos_proyecto.tex" -Pattern "todoo\{" |
        ForEach-Object { "PENDIENTE  $($_.Filename):$($_.LineNumber)  $($_.Line.Trim())" }
    exit
}
if ($Clean) { latexmk -C; exit }

latexmk -pdf -interaction=nonstopmode -halt-on-error main.tex
