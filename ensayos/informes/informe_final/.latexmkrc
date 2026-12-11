# latexmk para el informe final: pdflatex + bibtex, auxiliares y PDF en build/
$pdf_mode = 1;
$bibtex_use = 2;
$out_dir = 'build';
$pdflatex = 'pdflatex -interaction=nonstopmode -file-line-error -synctex=1 %O %S';
