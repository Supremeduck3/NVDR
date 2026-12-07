# Guia de teste

## Onde está cada coisa

```
src/          o codec, por parte: common/ (codificador aritmético, grão,
              restauração, extras, PNG), image/ (imagens: nvdr.c e as
              partes nvdr_*.inc que ele inclui), video/ (sequências,
              movimento), album/ (álbuns)
tools/        os CLIs (nvdr_encode/decode, nvdrv_encode/decode, nvdr_album,
              nvdr_png, nvdr_batch) e o envio por UDP (nvdr_send/recv.mjs)
web/          public/ (os decoders do navegador, o elemento <nvdr-img> e
              as páginas), wasm/ (o decoder C compilado para o navegador),
              server/ (o servidor da demo)
tests/        o gate de regressão, os crosschecks (C × WebAssembly), o
              fuzzer e as imagens de teste (domínio público, da NASA)
bench/        o benchmark contra AVIF, JPEG XL, WebP e JPEG, e os
              resultados; os benchmarks de vídeo
research/     os scripts por trás das medições do NOTEBOOK
doc/          este guia, o PROJETO, os FLUXOS e o NOTEBOOK
archive/      o codec v9 e dois módulos de um pipeline removido; não
              compilam no build
third_party/  stb_image.h, o único código de terceiros
build/        o que o `make` gera (fora do git)
data/         fotos, clipes e conjuntos baixados ou gerados (fora do git;
              veja data/README.md)
```

Os documentos: `PROJETO.md` explica o projeto parte por parte (comece
por ele), `README.md` é o resumo (em inglês), este guia é o passo a
passo, e `NOTEBOOK.md` é o caderno de medições, na ordem em que foram
feitas, com o que foi tentado e o que ficou de fora.

Havia um segundo codec no repositório (`src/` antigo, formato `.svbc`,
binário `image_to_svg`). Ele foi removido: com a taxa casada o NVDR saía
menor e 2,2 a 6,1 dB melhor nas seis imagens de teste da época, e ainda tem
truncagem progressiva, que o `.svbc` não tinha. Está tudo no histórico do
git se precisar — veja `archive/README.md`.

---

## Build

```bash
make
```

Precisa de `gcc` e `zlib` (`libz-dev` no Debian/Ubuntu). Saem quatro
binários na raiz: `nvdr_encode`, `nvdr_decode`, `nvdrv_encode` e
`nvdrv_decode`.

OpenMP é usado se estiver disponível (o Makefile detecta sozinho) e
paraleliza o ajuste de rampa. Sem ele compila igual, só mais devagar. A
saída é **idêntica bit a bit** nos dois casos — conferido contra hash
gravado e em 70 execuções.

Para rodar o gate de regressão:

```bash
make check
```

Ele checa cinco coisas em cada imagem de `tests/images/`:

1. **Determinismo** — codifica duas vezes, os dois arquivos têm que sair
   byte a byte iguais. Sem isso, qualquer medição A/B está medindo ruído.
2. **Qualidade** — decodifica de volta e compara contra
   `tests/baseline.json`, **por imagem**. Piso global não serve: as
   amostras vão de 21 a 30 dB, então uma queda que importa em uma some no
   meio das outras.
3. **Tamanho** — bytes contra a mesma baseline, para uma mudança que
   compra qualidade com bytes aparecer como o que é.
4. **Truncagem** — corta em 9 pontos; todo corte que já tem o começo da
   camada de cor tem que decodificar, e a qualidade não pode cair conforme
   os bytes aumentam.
5. **C contra WebAssembly** — o decoder da linha de comando e o do
   navegador (o mesmo C, compilado para WebAssembly) têm que dar os
   mesmos pixels, em todas as camadas, em arquivo cortado, danificado e
   com buracos.

E mais uma, sobre uma sequência de 12 quadros que ele também gera na hora:
**deriva**. O encoder tem que predizer da própria reconstrução, nunca do
quadro fonte, porque é só isso que o decoder tem. Errar isso é a forma
clássica de um codec derivar. Conferi que o gate pega: trocando o laço de
reconstrução pelo quadro fonte, o arquivo fica **78,7% menor** — um teste
que só olhasse tamanho chamaria de melhoria — e custa **8,90 dB** até o
quadro 12.

Ele também **gera três imagens sintéticas** na hora (`blocos`, `circulos`,
`degrade`) e passa elas pelos mesmos testes. Elas existem porque o
`tests/images/` é só foto, e foto escondeu uma regressão que custou 5,5 dB numa
imagem de formas chapadas — árvore que satura reage à tolerância no
sentido oposto de árvore que não satura.

Quando uma mudança for melhoria de verdade e não regressão, você regrava a
baseline:

```bash
python3 tests/verify.py --update
```

Conferi que ele pega: reintroduzindo a tolerância velha, ele reprova 7
amostras e sai com código 1, com `circulos` acusando -4,60 dB.

---

## O jeito mais rápido de ver funcionando

```bash
node web/server/server.js
```

Abre `http://localhost:3000`. A página tem duas abas, **Imagem** e **Vídeo**.

O servidor só atende a própria máquina: a página codifica o que mandarem
e não tem senha. Para abrir do celular ou de outro computador da rede,
rode `node web/server/server.js --lan` (ou `NVDR_HOST=0.0.0.0 node web/server/server.js`).

### Vídeo

Arrasta um MP4, WebM, MOV, MKV ou AVI. O servidor usa o **GStreamer da sua
máquina** (ou o ffmpeg, se o GStreamer não estiver lá) para extrair os quadros, codifica com `nvdrv_encode`, e o player
toca no navegador. Um `.nvdrv` já codificado também pode ser arrastado —
esse toca direto, sem passar pelo servidor.

- Precisa de `gst-launch-1.0` no PATH, com os plugins base, good e libav
  (no Ubuntu/Debian: `sudo apt install gstreamer1.0-tools
  gstreamer1.0-plugins-good gstreamer1.0-libav`; H.264 e HEVC vêm do
  libav). No Windows, o instalador do GStreamer (pacote "runtime",
  MSVC 64-bit, instalação completa) não põe nada no PATH, mas o servidor
  acha sozinho pela variável `GSTREAMER_1_0_ROOT_MSVC_X86_64` que ele cria
  — abra um terminal novo depois de instalar. Ou deixe o
  `scripts\setup_gstreamer.ps1` fazer isso: ele roda o instalador que
  estiver em Downloads, põe o GStreamer no PATH e confere os plugins
  (`powershell -ExecutionPolicy Bypass -File scripts\setup_gstreamer.ps1`). No macOS, o pacote oficial
  também é achado sem PATH. Ao subir, o servidor mostra qual
  `gst-launch-1.0` vai usar. Se estiver em outro lugar:
  `NVDR_GST_LAUNCH=/caminho/gst-launch-1.0 node web/server/server.js`.
- Sem GStreamer, ou se ele não tiver o plugin daquele formato, o servidor
  tenta o `ffmpeg` (`NVDR_FFMPEG=/caminho/ffmpeg` para apontar). Sem
  nenhum dos dois, a página avisa.
- O fps é lido do próprio arquivo (pelo GStreamer; no ffmpeg, com
  `ffprobe` se houver, senão pela descrição que o `ffmpeg` dá da entrada),
  vídeo de celular gravado de pé sai de pé, e os quadros são extraídos
  **sem reamostrar** — reamostrar duplica quadros, e quadro duplicado é
  predição perfeita, o que faria o codec parecer melhor do que é.
- **Duração** (3 a 20 s) e **largura máxima** limitam o trabalho: codificar
  é a direção lenta, e os quadros ficam em PNG no disco enquanto isso.
  Com os padrões (5 s, 1280 px), um clipe de 960×540 levou 14 s ida e volta.
- **Qualidade** escolhe o `--q` dos quadros intra (os preditos usam 1,2×):
  Máxima 12, **Alta 17 (padrão)**, Média 24, Leve 34. O padrão era 24, o
  do próprio encoder, e deixava grama e pele visivelmente moles em 720p.
  Num clipe de teste de 960×540 com panorâmica, zoom e um objeto se
  movendo, Alta dá 36,7 dB a ~1,1 Mbit/s e Média 34,6 dB a ~0,6 Mbit/s.
- **Estrutura**: com quadros B (padrão, arquivo menor) ou **ao vivo**, sem
  quadros B (`--bframes 0`): cada quadro só depende dos anteriores, como
  numa transmissão.
- **Referências**: duas (padrão, `--refs 2`) deixa cada quadro P prever
  das duas âncoras anteriores, e o encoder fica com o que custar menos;
  economiza 2 a 6% ao vivo e até 0,8% com quadros B, por uns 6% (com B)
  a 60% (ao vivo) a mais de tempo. Uma (`--refs 1`) é o comportamento
  antigo. (`--refs-estimate` escolhe pela predição e codifica uma vez
  só, mas medido não economiza tempo e perde parte do ganho: fica só
  como opção da linha de comando.)
- **Taxa alvo** (`--kbps N`): em vez de uma qualidade fixa, uma taxa
  média. O encoder codifica uma amostra do vídeo em dois passos de
  qualidade, calcula o passo que dá a taxa pedida e codifica tudo com
  ele: a qualidade fica constante e os bytes vão para onde a imagem
  precisa. Acerta a taxa a poucos por cento e leva umas 2 vezes o tempo.
  Não é um teto: um trecho agitado passa da média.
- **Som**: se o vídeo enviado tem som e o servidor tem ffmpeg, a trilha
  vai junto (Opus, 64 kbit/s), guardada inteira depois do último quadro
  do `.nvdrv`, e o player toca em sincronia. Na linha de comando:
  `--audio trilha.webm` (ou .ogg, .m4a, .mp3). Um arquivo cortado toca
  mudo: o som é a última coisa nele.
- **Velocidade** rápida é o `--fast`.
- **Prévia do PNG** e **Pontilhado** valem para o botão "Baixar como PNG"
  (veja "Compartilhar como PNG"); são as mesmas nas duas abas.

O player mostra, por quadro, quanto custou **decodificar** e **exibir**
contra o orçamento do fps do vídeo, e quantas vezes travou. A faixa embaixo
é o arquivo inteiro: cada barra é um quadro, larga pelos bytes que custou,
alta se for intra. Clicar ou arrastar corta o arquivo ali — um prefixo do
arquivo é um prefixo do filme, e o quadro onde o corte cai ainda aparece.

### Imagem

Arrasta uma imagem e pronto. Antes, dá para escolher:

- **Qualidade**: Máxima (`--q 12`), Alta (17), **Média (24, padrão)**, Leve (34).
- **Modo**: **Direcional** (padrão na página, `--directional`): cada bloco
  é previsto dos vizinhos já decodificados, e o arquivo sai bem menor;
  **Progressivo**: chega em camadas, cor primeiro e detalhe depois.
- **Fatias** (`--slices N` ou `--slices auto`): o arquivo em faixas
  independentes de N linhas de blocos. Servem para duas coisas:
  - **velocidade**: o encoder codifica uma fatia por núcleo. "Automático"
    é o padrão do `nvdr_encode`, do `nvdr_batch` e da página: umas 16
    fatias pela altura da imagem, e nenhuma abaixo de 512×512, onde a
    imagem codifica rápido de qualquer jeito e cada fatia custa mais. No
    modo direcional, que leva segundos, uma foto de 768×512 codifica 3,3
    vezes mais rápido em 4 núcleos, por 0,8% a mais de bytes. O arquivo é
    o mesmo em qualquer máquina, com 1 ou 16 núcleos. `--slices 0` tira.
  - **rede ruim**: um pacote perdido estraga só até a próxima fatia, não
    o resto da camada. "A cada 64 px" (`--slices 2`) custa ~0,5% no
    progressivo. Veja "Mandar por rede ruim" abaixo.

  "Nenhuma" dá o menor arquivo.
- **Velocidade**: rápida é o `--fast` (só no direcional), 2 a 3 vezes mais
  rápida por ~1% a mais de bytes.
- **Grão de sensor**, como no `--grain`.

Um PNG com **transparência** continua transparente: o canal alfa vai
como uma imagem à parte depois das camadas (uns 5% do arquivo), a página
mostra, e `build/nvdr_decode arquivo.nvdr saida.png` grava um PNG com alfa.
O **perfil de cor** (ICC) da foto também vai junto e volta no PNG
decodificado; a página não aplica o perfil. `--no-extras` deixa os dois
de fora.

Depois aparecem:

- as camadas lado a lado (só cor, e cor + textura), com bytes acumulados
- um slider que corta o arquivo para simular download interrompido
- o relatório do encoder embaixo

É o caminho mais curto para *olhar* o resultado. O CLI abaixo é para
*medir*.

---

## CLI

### Codificar

```bash
build/nvdr_encode tests/images/iss_station.jpg /tmp/m.nvdr
```

```
tests/images/iss_station.jpg  768x512  q 24/24  blocks 4..32  colour 4:2:0  deblock 8/8
  layer       stored  cumulative     PSNR
  COR            2446        2626    23.93 dB
  TEX-BAIXA       4266        6892    28.67 dB
  TEX-ALTA       3843       10735    31.93 dB
  leaves 4/8/16/32: 1660/1281/636/215, 2285 with texture
  planes Y/Cb/Cr: 87.1%/4.7%/8.2% of the leaves' bits
```

Desde o formato v10, a imagem é uma **quadtree de blocos quadrados** de 4 a
32 px, e cada bloco carrega duas coisas: uma **cor** (prevista pelos
vizinhos, mais uma pequena correção) e, se compensar, a **textura** do
bloco, como coeficientes de DCT do tamanho do bloco. Um bloco só com cor é
exatamente um retângulo chapado do formato antigo.

Como ler:

- **COR** — a primeira camada: a árvore e a cor de cada bloco. Sozinha já
  é uma imagem inteira de blocos chapados.
- **TEX-BAIXA** — a segunda camada: as frequências baixas da textura de
  **todos** os blocos. Com ela a imagem inteira já tem a textura grossa.
- **TEX-ALTA** — a terceira: o detalhe fino.
- **stored** — o tamanho real da camada no arquivo, que é também o que
  trafegaria na rede.
- **cumulative** — soma até aqui, mais o header: quantos bytes um decoder
  precisa ter recebido para exibir essa camada inteira.
- **PSNR** — medido **decodificando o arquivo de volta**, não a partir do
  estado interno do encoder.
- **leaves** — quantos blocos de cada tamanho a árvore escolheu, e quantos
  levam textura. Blocos grandes onde a imagem é lisa, pequenos onde tem
  detalhe.

**Para o olho ou para o PSNR.** Por padrão (`--tune perceptual`) o
codificador gasta os bytes onde o olho vê: passo mais grosso nos tiles
movimentados (folhagem, cabelo, grão), onde o erro some, e mais fino nos
lisos (céu, pele, parede), onde ele aparece (`--aq`, 0,6); e, na hora de
escolher os níveis, pesa menos o erro do detalhe fino (`--hf`, 2); e o
passo cresce com a frequência, como nas tabelas do JPEG (`--fq`, 8: no
detalhe mais fino o passo é até 5 vezes o do bloco); e as cores vão no
espaço XYB do JPEG XL (`--xyb`), que imita os cones do olho e gasta mais
níveis no escuro, em vez de YCbCr (imagens de até 256×256, mais
desenhos que fotos, ficam em YCbCr). Com o mesmo SSIMULACRA2 ou
Butteraugli o arquivo sai 20 a 29% menor; com o mesmo PSNR, 13 a 20%
maior. `--tune psnr` volta ao codificador que só olha o PSNR (o que as
comparações antigas mediram). Passo por frequência e XYB são o
contêiner 22 (23 numa imagem pequena), que decodificadores anteriores
recusam; com `--fq 0 --no-xyb` o arquivo volta a ser 19.

**Esforço.** No modo `--directional`, o codificador testa para cada
bloco vários modos de previsão e tipos de transformada. Com `--effort 2`
(o padrão) ele descarta cedo os que não vão ganhar: 2,4 vezes mais rápido
que `--effort 3`, que testa tudo, e no SSIMULACRA2 e no Butteraugli o
arquivo sai até 1% menor (no PSNR, 1 a 2% maior). `--fast` corta mais
ainda.

**Paleta e sem perda.** Desenho, gráfico, captura de tela, ícone,
código: o que é desenhado pode sair sem perda nenhuma (o PSNR aparece
como 99 dB, que é como o decoder escreve "idêntico"):

- até 256 cores, como **paleta** (contêiner 20): as cores, e para cada
  pixel qual delas é;
- com qualquer número de cores, **sem perda** (contêiner 21): cada pixel
  copiado do vizinho, de um trecho que já apareceu (como o ZIP faz), de
  uma das 256 cores recentes, ou previsto e corrigido.

O codificador tenta quando a imagem parece desenhada (um quinto dos
pixels igual ao da esquerda) e fica com o sem perda se ele custar menos
que o modo normal, pesando a perda deste. A imagem inteira vai na
primeira camada. `--lossless` força, `--no-lossless` deixa só a paleta,
`--no-palette` tira a paleta. Contra PNG, WebP e JPEG XL sem perda:
`research/lossless_bench.sh imagem.png`. Um arquivo cortado no
meio mostra as linhas que chegaram e continua o resto só com a previsão.

### Decodificar

```bash
build/nvdr_decode /tmp/m.nvdr /tmp/saida.png
```

Termine o nome em `.png` e sai PNG; qualquer outra extensão sai PPM.

Só a camada de cor, ou cor + textura baixa:

```bash
build/nvdr_decode /tmp/m.nvdr /tmp/cor.png   --layer 0
build/nvdr_decode /tmp/m.nvdr /tmp/baixa.png --layer 1
```

Para medir a qualidade junto:

```bash
build/nvdr_decode /tmp/m.nvdr /tmp/saida.png --compare tests/images/iss_station.jpg
```

### Testar a garantia de truncagem

Cortar o arquivo em qualquer ponto depois do começo da camada de cor ainda
produz imagem. Cada camada é enviada em blocos de 32×32, de cima para
baixo, e a textura vem em duas: primeiro a **grossa da imagem inteira**,
depois o detalhe. Um bloco de cor que não chegou fica **cinza**, e um
bloco de textura que não chegou mostra o que a camada anterior deu a ele.

```bash
SZ=$(stat -c%s /tmp/m.nvdr)
for pct in 3 10 30 50 75 100; do
  head -c $((SZ*pct/100)) /tmp/m.nvdr > /tmp/t.nvdr
  printf "%3d%% -> " $pct
  build/nvdr_decode /tmp/t.nvdr /tmp/t.png --compare tests/images/iss_station.jpg
done
```

No iss_station: 30% do arquivo dá 24,5 dB, 50% dá 27,1 dB, 75% dá
29,3 dB e 100% dá 31,9 dB. A qualidade nunca cai com mais bytes.

O único corte que não produz imagem é antes dos primeiros bytes da camada
de cor. Nesse caso o decoder diz isso e sai com erro, que é o contrato,
não uma falha.

---

## Parâmetros que valem mexer

```bash
build/nvdr_encode entrada.jpg saida.nvdr --q 24
```

- **`--q N`** — o passo de quantização, **o** botão de qualidade. Menor é
  melhor e maior. O default 24 foi escolhido para as amostras saírem do
  tamanho que o formato antigo dava, ou menores, com cerca de +9 dB. No
  iss_station: `--q 12` dá 26 KB a 36,0 dB, `--q 24` dá 11 KB a
  31,9 dB, `--q 48` dá 5 KB a 29,5 dB.
- **`--chroma-q F`** — o passo do croma relativo ao da luma (default 1,0,
  que mediu melhor que 1,5 e 2,5).
- **`--deadzone F`** — de 0 a 0,5: quanto um coeficiente pequeno tende a
  virar zero. Default 0,1, o melhor medido.
- **`--lambda F`** — o peso dos bits contra o erro na decisão de dividir um
  bloco. Quase não muda nada entre 0,06 e 0,3; default 0,12.
- **`--max-block N` / `--min-block N`** — o maior e o menor bloco (4 a 32).
  32 ganhou de 16 por até 0,5 dB.
- **`--band N`** — onde a textura se divide entre as camadas baixa e alta
  (default 8; `0` deixa tudo numa camada só). Com 8, metade do arquivo dá
  em média +2,4 dB contra `0`, e o arquivo sai ~1% menor.
- **`--directional`** — cada bloco é previsto a partir dos vizinhos já
  decodificados, ao longo de uma de 15 direções (os ângulos do HEVC).
  Deixa a imagem ~5% menor, mas ela deixa de ser progressiva: cor e
  textura são lidas juntas e a imagem só aparece inteira. Os quadros intra
  dos vídeos usam isso sempre. Junto vem a escolha da transformada por
  bloco (DCT, DST-VII ou identidade, 7 combinações), mais ~2,3% menor pelo
  mesmo PSNR e ~2x o tempo de codificação; `--no-adaptive-tx` desliga.
- **`--no-deblock`** — desliga o filtro que suaviza as emendas entre blocos.
- **`--no-restore`** — não manda o filtro de restauração. Por padrão o
  encoder ajusta um filtro à imagem decodificada (no estilo do ALF do VVC)
  e o manda em algumas dezenas de bytes; o decodificador o aplica depois do
  deblocking e, num vídeo, os quadros seguintes são previstos da imagem já
  restaurada. Nas seis amostras vale −3,6% de bytes na mesma qualidade;
  nos clipes, −5,2%. Só entra quando paga os próprios bytes.
- **`--chroma auto|420|444`** — guardar a cor em meia resolução (420),
  inteira (444) ou deixar o encoder escolher (auto, o padrão: fotos saem
  em 420, gráficos e bordas de cor pura em 444).
- **`--grain off|auto|on`** — síntese de grão: tira o ruído de sensor,
  codifica a foto limpa e o decodificador recria um grão igual. Para fotos
  noturnas e de ISO alto (um céu estrelado caiu 32%). `auto` só liga se a
  foto for ruidosa; desligado por padrão. Na página, o seletor "Grão de
  sensor" faz o mesmo.
- **`--quiet`** — só grava o arquivo, sem a tabela por camada (que decodifica
  o arquivo três vezes para medir o PSNR).

---

## Álbum: várias imagens num arquivo só

```bash
build/nvdr_album pack /tmp/album.nvda tests/images/*.jpg
build/nvdr_album unpack /tmp/album.nvda /tmp/saida --compare tests/images
```

As imagens vão em ordem num `.nvda`. Cada uma é codificada de um de dois
jeitos, e o encoder escolhe:

- **prevista de uma foto anterior**: de **qualquer uma** das últimas 8
  (`--window N`, até 32), desde que do mesmo tamanho. O encoder procura as
  mais parecidas por miniatura e tenta as duas melhores. Usa o mesmo
  mecanismo dos quadros de vídeo: movimento em quarto de pixel, skip e só
  o que mudou. Serve para rajada, mesmo cenário, capturas de tela, e
  também para um ensaio que vai e volta entre dois assuntos.
- **sozinha**, quando nenhuma anterior ajuda.

A comparação é feita **com a mesma qualidade**: a versão prevista é
refinada até ficar tão boa quanto a sozinha, e só ganha se continuar
menor. O `pack` mostra, por imagem, o tipo escolhido (`prevista #k` diz de
qual foto), quanto ela custou e quanto custaria sozinha.

Para tirar **uma foto só** do álbum (decodifica só ela e as de que depende):

```bash
build/nvdr_album unpack /tmp/album.nvda /tmp/saida --only 3
```

Na página, solte **várias imagens de uma vez** na aba Imagem: elas viram
um álbum, mostrado em grade com o tamanho de cada uma. Um `.nvda` pronto
abre direto.

**Quanto economiza:**

| álbum | economia |
|---|---|
| fotos sem relação | 0% (nunca fica maior) |
| fotos do mesmo cenário, 0,4 s entre elas | ~39% |
| rajada, 0,12 s entre elas | ~58% |
| dois cenários intercalados | ~66% (com `--window 1` seria 0%) |

Álbuns de fotos grandes demoram: cada foto é codificada sozinha e,
quando parece com uma anterior, também prevista dela, para comparar. Fotos
cujas miniaturas diferem mais que `--distance` (10 por padrão) nem são
tentadas. Numa máquina de 4 núcleos, três fotos de 13,5 Mpx levam ~20 s
sem relação entre si e ~47 s quando uma repete a outra.

`--fluid` liga o **codebook fluido** (as probabilidades do codificador
aritmético passam de uma foto para a próxima): mais ~0,7%, mas aí cada foto
depende de todas as anteriores e o álbum só pode ser lido em ordem. Por
isso vem desligado.

### Usando num site

O arquivo continua com as propriedades quando vai para um site. Coloque
o `nvdr-img.js` (e `nvdr.js`, `package.json`, `nvda.js`, `nvdrv.js`, `nvdr-decoder.js`,
`nvdr-worker.js`, `nvdr-tasks.js`, `nvdr-wasm.js` e `nvdr.wasm`) junto do
site e use o
elemento no lugar do `<img>`:

```html
<script type="module" src="nvdr-img.js"></script>
<nvdr-img src="foto.nvdr" alt="Montanha"></nvdr-img>
<nvdr-img src="galeria.nvda#3" alt="Terceira foto do álbum"></nvdr-img>
<nvdr-img src="galeria.nvda#praia.jpg"></nvdr-img>
```

- **Uma imagem `.nvdr`** aparece enquanto baixa e melhora a cada byte.
- **Uma foto de álbum** baixa só o índice, ela e as fotos de que ela
  depende (requisições HTTP com `Range`), não o álbum inteiro. Várias fotos
  do mesmo álbum na página compartilham o que já baixaram: uma grade com o
  álbum todo baixa o tamanho do álbum, uma vez.
- A decodificação usa o **decodificador C compilado para WebAssembly**
  (`nvdr.wasm`, ~68 KB), o único que existe no navegador: sem ele a
  página avisa que não consegue decodificar. Para recompilar: `make wasm`
  (precisa só de clang e wasm-ld).
- A decodificação roda num **Web Worker**: uma foto grande leva segundos
  para decodificar, e a página continua rolando e respondendo enquanto
  isso. Navegador sem suporte a worker de módulo decodifica na própria
  página, com o mesmo resultado.
- Qualquer servidor estático serve (nginx, Apache, CDN, S3: todos aceitam
  `Range`). Se o servidor não aceitar, o álbum vem inteiro e funciona igual.

Para ver funcionando:

```bash
make demo          # gera web/public/demo/estacao.nvdr e web/public/demo/galeria.nvda
node web/server/server.js     # abra http://localhost:3000/galeria.html
```

---

## Uma pasta inteira

```bash
build/nvdr_batch ~/Fotos                 # as imagens da pasta, em ~/Fotos/nvdr/
build/nvdr_batch ~/Fotos /mnt/backup -r  # e as das subpastas, em outra pasta
```

Codifica todas as imagens (JPEG, PNG, BMP, TGA, GIF, PPM) de uma pasta,
no modo direcional (o de arquivo menor), **uma imagem por núcleo**, e
mantém a árvore de pastas na saída.

- `-r` inclui as subpastas; `--as png` grava o PNG com o NVDR dentro, e
  `--as both` os dois; `--q`, `--fast`, `--grain` e `--progressive` como
  no `nvdr_encode`.
- **Dá para parar e continuar**: imagem cuja saída já é mais nova é pulada
  (`--force` refaz), e nenhum arquivo fica pela metade.
- Na página, o painel **Pasta inteira** (aba Imagem) faz o mesmo: digite o
  caminho da pasta, escolha as opções acima dele e acompanhe pela **barra
  de progresso**, com o tempo que falta e um botão **Parar**. Só funciona
  com a página aberta na própria máquina (`localhost`), porque mexe nas
  pastas dela.
- JPEGs pequenos e muito comprimidos (fotos de site) podem sair maiores em
  q24; foto de câmera sai uma fração do tamanho.

---

## Mandar por rede ruim

Numa rede que perde pacotes e não pede de novo (rádio, satélite, um
canal só de ida), o que chega é o arquivo com buracos. Três peças
trabalham juntas:

1. **Fatias** no encoder: `--slices 2` (ou "Pontos de ressincronização"
   na página). Um buraco estraga só até o próximo ponto.
2. **Buracos** no decoder: diga quais bytes não chegaram e ele decodifica
   o resto. Cada camada de cada fatia vai até o primeiro byte faltando.

   ```bash
   build/nvdr_encode tests/images/iss_station.jpg /tmp/m.nvdr --slices 2
   build/nvdr_decode /tmp/m.nvdr /tmp/saida.png --missing 1500-2700,20000-21200
   ```

   No navegador é o último argumento de `decode()` em `nvdr.js`: uma lista
   de pares `[início, fim)`.
3. **FEC** em `web/public/nvdr-fec.js`: `packetize(arquivo)` corta em pacotes
   numerados e acrescenta paridade Reed-Solomon, mais na cor (0,5) que na
   textura (0,25 e 0,1); `reassemble(pacotesQueChegaram)` recompõe o que
   der e devolve `{ data, holes }` para o `decode()`. Custa ~20% a mais de
   bytes.

No satélite simulado (5% de perda em rajadas), os 10% piores casos sobem
de 23 dB (sem nada) para 28 dB (fatias + FEC), e a foto chega inteira em
80% das vezes em vez de 49%. Para medir com outras fotos e redes:

```bash
node research/badnet.mjs tests/images/iss_station.jpg --scenario sat,2g \
     --slices 2 --protect 0.5,0.25,0.1 --runs 200
```

Se há como pedir de novo (TCP, HTTP), isso continua mais rápido: o FEC é
para quando não há volta, ou a volta demora demais.

Para mandar de verdade, por UDP, de uma máquina para outra:

```bash
# na máquina que recebe (grava /tmp/rx<id>.nvdr e /tmp/rx<id>.png)
node tools/nvdr_recv.mjs /tmp/rx 5004

# na máquina que envia
node tools/nvdr_send.mjs /tmp/m.nvdr 192.168.0.20 5004 --kbps 64
```

`--drop 0.05 --burst 3` no envio joga pacotes fora de propósito, para
ver o que acontece. O que a paridade não recupera, o receptor decodifica
com buracos; uma faixa que ficou sem cor, entre duas que chegaram, é
preenchida com um degradê entre elas em vez de ficar cinza.

## Compartilhar como PNG

```bash
build/nvdr_png /tmp/foto.nvdr /tmp/foto.png
build/nvdr_png --extract /tmp/foto.png /tmp/de_volta.nvdr
```

O `foto.png` é um PNG normal: qualquer celular, navegador ou visualizador
mostra uma **prévia**, e o `.nvdr` inteiro vai **dentro** dele, num bloco
privado que os visualizadores ignoram. Serve também para álbum (`.nvda`,
a prévia é a primeira foto) e vídeo (`.nvdrv`, o primeiro quadro).

A prévia é a maior que couber (até 640 px) **sem custar mais que o próprio
`.nvdr`**, então o PNG fica com mais ou menos o dobro do `.nvdr`: a
iss_station em q24 dá 11 KB de `.nvdr` e 22 KB de PNG, com prévia de 152 px. São 256
cores com pontilhado, para pele e céu não ficarem em faixas.

- `--budget F` muda o limite (prévia até F vezes o `.nvdr`; 0 desliga),
  `--preview N` o tamanho máximo (0 = inteira), `--colours N` as cores
  (0 = cores completas) e `--dither N` o pontilhado (0 a 100, 0 desliga).
- Na página, um PNG desses solto na aba Imagem ou Vídeo abre o NVDR de
  dentro, e cada resultado tem o botão **Baixar como PNG**.
- `<nvdr-img src="foto.png">` mostra o NVDR de dentro, desenhando enquanto
  baixa como com um `.nvdr`.
- **Cuidado:** WhatsApp, Instagram, X e Facebook recomprimem a imagem e
  jogam o bloco fora; quem recebe vê só a prévia. E-mail, Google Drive,
  GitHub e Discord (como arquivo) mantêm o arquivo inteiro.

---

## Vídeo

```bash
build/nvdrv_encode pasta_de_quadros/ saida.nvdrv
build/nvdrv_decode saida.nvdrv --out reproduzido/ --compare pasta_de_quadros/
```

Os quadros são lidos em ordem de nome (`f000.png`, `f001.png`, …), em PNG,
JPG, BMP ou PPM. O encoder imprime por quadro se ele saiu INTRA ou predito,
quanto custou e qual vetor de movimento achou — se um quadro predito fica
do tamanho de um intra, a predição não está funcionando e isso tem que
aparecer, não ser diluído numa taxa média.

Parâmetros:

- **`--gop N`** — força um quadro intra a cada N (default 48, dois segundos
  a 24 fps). Serve para entrar no meio do stream e para um erro não
  contaminar o resto do filme. `0` deixa só o quadro 0 intra: menor e sem
  busca.
- **`--search N`** — raio da busca de movimento global, em pixels (default
  12). `0` fixa a referência no lugar, o que medido **não presta**: com um
  pan de 3 px/quadro a referência co-localizada vale 7%, e com um vetor
  global vale 61%.
- **`--intra-thresh F`** — erro médio absoluto acima do qual o quadro vai
  intra mesmo fora do GOP (default 24). É assim que corte de cena é
  detectado, não declarado.
- **`--q N`** — o passo de quantização dos quadros intra (default 24), e
  **`--pred-q N`** o dos quadros P (default 1,6× o `--q` com quadros B,
  1,2× sem).
- **`--block N`** — movimento por bloco de NxN, com vetores em **quarto de
  pixel** (default: 16 a partir de 0,2 Mpx, 8 abaixo; `0` usa um vetor só
  para o quadro todo).
- **`--mv-lambda N`** — quanto um bit de vetor pesa contra o erro do bloco
  (default 16).
- **`--bframes N`** — quadros B entre duas âncoras (default 7; `0` volta a
  só quadros P). Cada B é previsto do quadro decodificado mais próximo antes
  e do mais próximo depois, por bloco de um, do outro ou da média dos dois.
  Nos clipes de teste isso deixou o arquivo **11 a 31% menor** na mesma
  qualidade.
- **`--b-q-step F`** — quanto cada nível de B é mais grosso que os P
  (default 0,65: níveis 1, 2 e 3 a 1,65×, 2,3× e 2,95× o passo dos P).
- **`--lookahead N`** e **`--tpl F`** — antes de um quadro intra o encoder
  olha até N quadros à frente (default 16) e dá q mais fino às regiões que
  eles vão reaproveitar, com intensidade F (default 1; `0` desliga). Rende
  de 0 a 3% nos clipes de teste.
- **`--tf N`**, **`--tf-strength F`** e **`--tf-levels L`** — filtro
  temporal: antes de codificar cada âncora (quadro I ou P), o encoder a
  alinha por movimento com os N quadros de cada lado (default 7) e tira a
  média onde eles concordam, pesando pelo ruído medido no próprio clipe
  (força F, default 4). O ruído some da referência que o grupo inteiro
  copia. Num clipe com ruído de sensor o arquivo fica **~21% menor** na
  mesma qualidade; num clipe limpo não muda nada (o filtro percebe que
  não há ruído). `--tf-levels 1` filtra também o B do meio do grupo, o
  que não rendeu nada medível; `--tf 0` desliga.
- **`--skip-k F`** — quão facilmente um quadro predito deixa um bloco
  **exatamente como estava** no quadro anterior, em vez de recodificar a
  pequena diferença (default 0,25; `0` corrige todos). É o que tira a
  cintilação do fundo parado: sem isso, 5,5% dos pixels de um fundo
  parado mudavam a cada quadro, e com o padrão são 1,3%, com 19% menos
  bytes. Valores maiores economizam mais, mas deixam o erro do quadro
  anterior se arrastar; acima de ~0,5 perde para simplesmente aumentar o
  `--q`.

No clipe de referência de 960×540, `--q 20` dá **622 kbit/s a 36,8 dB**.
O VP8 faz 605 kbit/s a 37,2 dB. A interpolação de quarto de pixel usa o
filtro de 6 taps do H.264, que no laço fechado vale ~1 dB sobre a
bilinear.

Quando o quadro intra sai com a cor em meia resolução (4:2:0, o que toda
fotografia faz), os quadros preditos seguem: o resíduo também vai em
4:2:0 e passa pelo filtro de desblocagem. Em BD-rate, a mesma qualidade
de luma sai **6 a 8% menor** nos clipes limpos e **23% menor** num clipe
com ruído de sensor. Desenho e tela (intra em 4:4:4) ficam como antes.

Desde o formato de sequência 10, um quadro P ou B não é mais o erro
contra a predição: cada bloco escolhe entre copiar a predição por
movimento (modo INTER) ou se prever dos vizinhos já decodificados, como
um quadro intra. Isso ajuda onde algo entra em cena ou é descoberto. O
decodificador precisa da predição para ler o quadro, então arquivos v9
não abrem mais; recodifique-os.

O formato 11 suaviza as emendas entre blocos com movimentos diferentes
(OBMC): perto da borda, cada bloco mistura a própria predição com a que
o movimento do vizinho faria dos mesmos pixels. Rende ~2% nos clipes com
movimento. Arquivos v10 também precisam ser recodificados.

Para comparar com os codecs do navegador (VP8, VP9 e AV1 via WebCodecs):

```bash
node bench/bench_video.mjs pasta_de_quadros/
```

E com os melhores encoders que existem, offline e nos presets lentos
(libaom AV1, x265, x264 e libvpx VP9, pelo ffmpeg). Esse é o comparativo
que importa: os encoders do navegador são de tempo real e bem mais fracos.
O ffmpeg com esses encoders vem com `pip install imageio-ffmpeg`:

```bash
node bench/bench_video_offline.mjs pasta_de_quadros/ [--only av1,hevc]
```

Contra codificar cada quadro sozinho, nas sequências sintéticas: **−66,6%
a −75,1% com qualidade igual ou melhor**.

A truncagem agora vale nos **dois eixos** — um prefixo do arquivo é um
prefixo do filme, e o quadro em que o corte cai ainda aparece, na qualidade
que os bytes dele pagaram.

### Vários núcleos e vários computadores

Um vídeo com mais de um GOP (48 quadros por padrão) é codificado em
**trechos**, um por GOP, vários ao mesmo tempo, um por núcleo. Os trechos
são juntados no mesmo arquivo que uma passada só escreveria, **byte a
byte**. Não há opção para ligar isso: é o padrão. `--jobs N` limita
quantos trechos rodam juntos, e `--jobs 1` faz uma passada só.

Para usar **outros computadores da rede local**, em cada um deles:

```bash
make                 # o mesmo código do computador principal
node web/server/worker.js       # escuta na porta 3001 (ou: node web/server/worker.js 3005)
```

E no computador que serve a página, liste os outros ao iniciar:

```bash
NVDR_WORKERS=192.168.0.20,192.168.0.21:3005 node web/server/server.js
```

No Windows (PowerShell): `$env:NVDR_WORKERS="192.168.0.20"; node web/server/server.js`.

Ao subir, o servidor mostra os computadores que vai usar. Para cada vídeo,
ele divide os trechos entre todos, incluindo ele mesmo: cada computador
pega um trecho por núcleo. O relatório do vídeo diz quem codificou cada
trecho.

- **Sem senha:** o `web/server/worker.js` só atende endereços da rede local
  (192.168.x.x, 10.x.x.x, 172.16–31.x.x e o próprio computador), mas
  qualquer máquina dessa rede pode mandar trabalho para ele. Não o deixe
  rodando numa rede em que você não confia.
- **Mesmo formato:** um computador cujo `nvdrv_encode` escreve outro
  formato de sequência (código de outra versão) é ignorado. Rode `make`
  nos dois depois de atualizar o código.
- **Conferência das emendas:** cada trecho codifica o quadro intra em que
  começa, que o trecho anterior grava. Se dois computadores chegarem a
  quadros diferentes ali (compiladores ou bibliotecas que arredondam
  diferente), os trechos feitos fora são refeitos no computador principal.
  O arquivo nunca sai emendado errado.
- **Falhas:** um computador que cai ou não responde tem seus trechos
  refeitos no principal.

---

## Conferindo que o C e o navegador decodificam igual

Para vídeo o equivalente é `tests/crosscheck_seq.mjs`: compara o
**estado** dos dois decoders depois de cada quadro, não a imagem na tela.
Um quadro predito é um resíduo em cima desse estado, então um pixel de
diferença no quadro 1 vira outra referência no quadro 2 e o erro se
acumula — o player sairia do arquivo com cada quadro parecendo normal.

```bash
node tests/crosscheck_seq.mjs /tmp/saida.nvdrv
```

O gate (`make check`) roda os dois.

O decoder em C e o do navegador têm que produzir **os mesmos bytes** — se
divergirem, a página mostra algo que o formato não gravou. O do navegador
é o mesmo código C compilado para WebAssembly (houve uma cópia escrita à
mão em JavaScript; ela saiu, e cada mudança de formato passou a ser feita
uma vez só). Mesmo sendo o mesmo código, os dois passam por compiladores
diferentes, então o script compara os dois em todas as camadas, em vários
cortes, com bits trocados e com buracos:

```bash
node tests/crosscheck.mjs /tmp/m.nvdr
```

```
whole layer=0: identical (768x512, tiles 384/0 of 384)
whole layer=1: identical (768x512, tiles 384/384 of 384)
cut 3%: identical (768x512, tiles 182/0 of 384)
...
```

Sai com código 1 e aponta o primeiro pixel divergente se algo quebrar.
Precisa de `make` e `make wasm`. Vale rodar depois de mexer em qualquer
coisa em `src/`.

---

## Modelos iniciais: de onde vêm e como refazer

Os modelos do codificador aritmético não começam do zero: começam de
tabelas aprendidas, que vão dentro do código e portanto do formato.

- **Fotos:** `src/image/priors.h`, feito por `research/priors.c` a
  partir das amostras.
- **Vídeo (formato 22):** `src/video/seqpriors.h`, com uma tabela por classe de
  quadro (P e três tipos de B) e uma para o campo de movimento de P e de
  B. O quadro intra usa a tabela de fotos direcionais.

Para refazer a do vídeo, codifique clipes com `NVDRV_DUMP` e passe o que
saiu para `seqpriors`:

```bash
make build/seqpriors
for c in clean noisy multi long; do
  NVDRV_DUMP=/tmp/$c.bin build/nvdrv_encode data/video/bench/$c /tmp/$c.nvdrv --q 24 --jobs 1
done
build/seqpriors src/video/seqpriors.h /tmp/*.bin
make && make wasm
```

Com `NVDRV_DUMP` o codificador grava o formato 21, que começa de
probabilidades iguais, para que a tabela aprenda com os clipes e não
consigo mesma. Use `--jobs 1`, ou um arquivo de despejo por codificação.

**Mudar uma tabela muda o formato:** um arquivo feito com a tabela
antiga decodifica errado com a nova. Por isso elas só mudam junto com
um número de formato novo.

---

## Coisas que confundem

- **A página mostra a imagem em cores erradas, com a parte de baixo
  cinza, ou diz "Contêiner da versão X".** O encoder que o servidor usa e
  o decodificador da página são de versões diferentes. Depois de um
  `git pull`, rode `make` (o encoder é C) e recarregue a página sem cache
  (Ctrl+Shift+R), porque o navegador pode continuar com o `nvdr.js` ou o
  `nvdr.wasm` antigos.

**Foto de celular tirada em pé saía deitada.** A câmera grava a foto
como o sensor está e anota no EXIF qual lado fica para cima; o encoder
ignorava a anotação. Agora ele gira a foto ao carregar, como qualquer
visualizador faz, e o `.nvdr` já sai em pé.

**A página não abre do celular.** O servidor só atende a própria máquina
por padrão; rode `node web/server/server.js --lan`.

**Arquivos antigos (`.nvdr` v9 e v10, `.nvdrv` antes da versão 6) não abrem mais.** O formato mudou de
retângulos chapados para quadtree + DCT; recodifique a imagem. O codec
antigo está em `archive/nvdr_v9`, só para reproduzir medições antigas.

**Com qualidade baixa aparecem blocos.** Com `--q` alto, os blocos grandes
de 32×32 ficam chapados e as emendas aparecem. É o artefato típico de DCT.
O filtro de deblocking suaviza as emendas que têm textura de um dos lados;
entre dois blocos chapados a emenda é a própria imagem e fica.

**PSNR não enxerga tudo.** Ele mede erro absoluto, então é cego para onde
o erro está. Quando avaliar uma mudança, olhe a imagem, não só o número,
ou use uma métrica perceptual: `research/perceptual/percbd.py`
mede SSIMULACRA2 e Butteraugli (precisa de `pip install ssimulacra2` e da
libjxl 0.7).

**Uma foto granulada (céu noturno, parede texturizada) aparecia cheia de
pontos brancos na terceira camada ou na grade do álbum.** Os pixels
estavam certos; o navegador é que, ao reduzir o canvas, pegava um pixel a
cada 10×10 e jogava o resto fora, e sobravam grãos soltos. Agora a página
reduz a imagem pela média de todos os pixels, como o olho faria. Se ainda
aparecer, compare com `build/nvdr_decode arquivo.nvdr saida.png` aberto num
visualizador de imagens: se lá estiver limpo, o problema é de exibição.
