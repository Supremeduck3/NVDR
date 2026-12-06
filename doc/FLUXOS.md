# NVDR em diagramas de sequência

Cada diagrama abaixo segue um caminho pelo código, do começo ao fim: quem
chama quem, em que ordem, e o que volta. Os nomes nas setas são os das
funções e arquivos de verdade, para dar para abrir o código ao lado. O
GitHub desenha os diagramas (são [Mermaid](https://mermaid.js.org)); em
outro visualizador, o texto de cada um continua legível.

Para o que cada peça é e por que existe, veja `PROJETO.md`; para como
rodar, `GUIA.md`; para as medições, `NOTEBOOK.md`.

1. [Codificar uma imagem](#1-codificar-uma-imagem)
2. [Decodificar no navegador](#2-decodificar-no-navegador)
3. [Uma imagem chegando aos poucos](#3-uma-imagem-chegando-aos-poucos)
4. [Uma foto de um álbum, sem baixar o álbum](#4-uma-foto-de-um-álbum-sem-baixar-o-álbum)
5. [Codificar um vídeo pela página](#5-codificar-um-vídeo-pela-página)
6. [Tocar um vídeo](#6-tocar-um-vídeo)
7. [Dentro de um quadro de vídeo](#7-dentro-de-um-quadro-de-vídeo)
8. [Mandar por uma rede que perde pacotes](#8-mandar-por-uma-rede-que-perde-pacotes)
9. [Treinar os modelos iniciais do vídeo](#9-treinar-os-modelos-iniciais-do-vídeo)

---

## 1. Codificar uma imagem

`build/nvdr_encode foto.jpg foto.nvdr`. O codificador tenta mais de uma forma
de guardar a imagem e fica com a mais barata: cor inteira ou pela metade,
modelos iniciais firmes (v19) ou frouxos (v18) numa imagem pequena, e a
paleta ou o modo sem perda numa imagem desenhada.

```mermaid
sequenceDiagram
    autonumber
    actor U as Você
    participant CLI as nvdr_encode<br/>tools/nvdr_encode.c
    participant IMG as Leitura<br/>extras.c, nvdr_image.inc
    participant ENC as Codificador<br/>nvdr_encode.inc
    participant PAL as Paleta<br/>nvdr_palette.inc
    participant X as Extras<br/>extras.c

    U->>CLI: foto.jpg, --q, --directional, --slices...
    CLI->>IMG: nvdr_image_load_alpha()
    Note over IMG: pixels RGB, gira conforme o EXIF,<br/>transparência separada, cor média<br/>onde a imagem é invisível
    IMG-->>CLI: imagem RGB + canal alfa
    CLI->>IMG: nvdr_icc_read()
    IMG-->>CLI: perfil de cor, se houver
    CLI->>ENC: nvdr_encode_mem()
    opt grão de sensor ligado e foto ruidosa
        ENC->>ENC: encode_picture(): tira o ruído,<br/>guarda 22 bytes para o decodificador refazê-lo
    end
    opt --tune perceptual (o padrão)
        ENC->>ENC: encode_aq(): um deslocamento de passo por tile<br/>pela atividade (mais grosso onde é movimentado),<br/>passo que cresce com a frequência, cores em XYB (contêiner 22)
    end
    ENC->>ENC: encode_chroma(): cor pela metade (4:2:0)<br/>ou inteira (4:4:4), a mais barata
    ENC->>ENC: encode_mode(): quadtree, previsão,<br/>transformada, codificação aritmética<br/>(o RDOQ pesa menos o erro da alta frequência)
    opt imagem de até 256×256
        ENC->>ENC: de novo com os modelos iniciais da v18,<br/>fica com o menor arquivo
    end
    opt até 256 cores
        ENC->>PAL: palette_encode()
        PAL-->>ENC: as cores + um índice por pixel, sem perda
    end
    opt parece desenhada (ou --lossless)
        ENC->>ENC: lossless_encode() (nvdr_lossless.inc):<br/>cópias, cache de cores, previsão
    end
    ENC->>ENC: container_cost(): fica com a versão sem perda<br/>mais curta se ela custar menos que bytes + erro
    ENC-->>CLI: contêiner (versão 16, 19, 20, 21 ou 22)
    opt a imagem tem transparência
        CLI->>X: nvdr_alpha_append()
        X->>ENC: o alfa codificado como uma imagem cinza<br/>(costuma virar paleta)
        X-->>CLI: bloco ALPH depois das camadas
    end
    opt havia perfil de cor
        CLI->>X: nvdr_extra_append(ICCP)
    end
    CLI-->>U: foto.nvdr e a tabela de camadas e PSNR
```

---

## 2. Decodificar no navegador

O navegador usa o mesmo C do `nvdr_decode`, compilado para WebAssembly. A
decodificação roda num *worker*, para a página não travar; se o navegador
não consegue abrir um, as mesmas chamadas rodam na página.

```mermaid
sequenceDiagram
    autonumber
    participant P as Página<br/>index.html
    participant D as Despachante<br/>nvdr-decoder.js
    participant W as Worker<br/>nvdr-worker.js + nvdr-tasks.js
    participant J as nvdr.js
    participant B as Ponte<br/>nvdr-wasm.js
    participant C as nvdr.wasm<br/>web/wasm/api.c + src/

    P->>D: decoderFor('page').run({op: 'decode', bytes})
    D->>W: postMessage (os bytes são transferidos, não copiados)
    W->>W: runTask(): espera o nvdr.wasm carregar
    W->>J: decode(bytes, camada, ...)
    J->>J: readHeader(): versão, tamanho, camadas
    J->>B: decodeWasm()
    B->>C: nvdr_wasm_input(n), copia os bytes
    opt faltam pedaços (rede ruim)
        B->>C: nvdr_wasm_holes(k)
    end
    B->>C: nvdr_wasm_decode(n, camada)
    Note over C: decode_once(): cabeçalho, depois<br/>paleta (v20) ou camadas da quadtree,<br/>deblocking, restauração, grão
    C-->>B: ponteiro para os pixels RGB
    B->>B: copia os pixels para fora da memória do wasm
    B->>C: nvdr_wasm_release()
    B-->>J: {rgb, camadas presentes, blocos completos}
    J-->>W: resultado
    W->>W: alphaOf(): transparência, se houver<br/>shrinkRGB(): reduz ao tamanho mostrado
    W-->>D: postMessage (pixels transferidos)
    D-->>P: resolve a promessa
    P->>P: paintFitted(): desenha no canvas
```

---

## 3. Uma imagem chegando aos poucos

`<nvdr-img src="foto.nvdr">`. Qualquer começo do arquivo, passado o
cabeçalho, já é uma imagem inteira. O elemento redesenha conforme os
bytes chegam: primeiro a cor, depois a textura grossa, depois o detalhe.
Se o worker ainda está ocupado quando chega mais, os pedaços do meio são
pulados, não enfileirados.

```mermaid
sequenceDiagram
    autonumber
    participant S as Servidor web
    participant E as Elemento nvdr-img<br/>nvdr-img.js
    participant W as Worker<br/>nvdr-tasks.js

    E->>S: fetch(foto.nvdr)
    loop enquanto chegam bytes
        S-->>E: mais um pedaço
        E->>E: guarda no buffer
        alt o worker está livre
            E->>W: run({op: 'decode', bytes: tudo o que chegou})
            W-->>E: imagem com as camadas que chegaram
            E->>E: paint(): redesenha
        else o worker está ocupado
            E->>E: espera, e na volta manda o que tiver chegado até lá
        end
    end
    S-->>E: fim
    E->>W: última decodificação, arquivo inteiro
    W-->>E: imagem completa
    E->>E: evento 'load' com os bytes baixados
```

---

## 4. Uma foto de um álbum, sem baixar o álbum

`<nvdr-img src="galeria.nvda#3">`. O índice no começo do álbum diz onde
cada foto está e de quais fotos anteriores ela é prevista. Com pedidos de
intervalo (`Range`), só esses bytes descem.

```mermaid
sequenceDiagram
    autonumber
    participant S as Servidor web
    participant E as Elemento nvdr-img
    participant W as Worker<br/>nvdr-tasks.js
    participant A as nvda.js<br/>openAlbumImage()
    participant C as nvdr.wasm

    E->>W: run({op: 'albumImage', url, which: 2})
    W->>A: openAlbumImage(url, 2)
    A->>S: Range: o cabeçalho
    S-->>A: 206 Partial Content
    A->>S: Range: o índice
    S-->>A: onde está cada foto e de quem é prevista
    A->>A: a cadeia de referências da foto 3
    loop cada foto da cadeia, das mais antigas para a pedida
        A->>S: Range: os bytes dela (outro elemento da página<br/>pode já ter baixado, e aí reaproveita)
        S-->>A: bytes
        alt foto sozinha
            A->>C: decode()
        else prevista da anterior
            A->>C: nvdr_wasm_predict(): movimento + resíduo
        end
        C-->>A: pixels
    end
    A-->>W: a foto 3 e quantos bytes desceram
    W-->>E: imagem
    E->>E: paint() e evento 'load'
```

---

## 5. Codificar um vídeo pela página

`node web/server/server.js` e a aba Vídeo. O servidor extrai os quadros, chama o
codificador (dividindo os trechos com outras máquinas, se houver),
anexa o som e devolve o `.nvdrv` com o relatório num cabeçalho.

```mermaid
sequenceDiagram
    autonumber
    actor U as Você
    participant P as Página<br/>aba Vídeo
    participant SV as web/server/server.js
    participant X as GStreamer ou ffmpeg
    participant CL as web/server/cluster.js<br/>(outras máquinas)
    participant E as nvdrv_encode<br/>src/video/nvdrv.c

    U->>P: solta um vídeo
    P->>SV: POST /video (x-q, x-seconds, x-bframes...)
    SV->>X: extractFrames(): quadros PNG e o fps
    X-->>SV: f000.png ... f047.png
    alt outras máquinas configuradas (NVDR_WORKERS)
        SV->>CL: encodeShared(): um trecho entre<br/>quadros intra para cada máquina
        CL->>E: nvdrv_encode --from F --to T (em cada uma)
        E-->>CL: trechos
        CL-->>SV: arquivo emendado e relatório
    else só esta máquina
        SV->>E: nvdrv_encode quadros/ saída.nvdrv --fps --q
        Note over E: filtro temporal nas âncoras, TPL,<br/>busca de movimento, quadros P e B,<br/>um GOP por núcleo
        E-->>SV: saída.nvdrv e o relatório por quadro
    end
    opt o vídeo tem som
        SV->>X: addSound(): Opus em WebM
        SV->>SV: anexa depois do último quadro<br/>(marca 0xFF, NVAU)
    end
    SV-->>P: 200, o .nvdrv no corpo,<br/>X-Encoder-Report em base64
    P->>P: openSequence(): cabeçalho, onde está cada quadro,<br/>o som, e começa a tocar
```

---

## 6. Tocar um vídeo

O player pede um quadro por vez ao worker, em ordem de exibição. O
decodificador de sequência é o `nvdrv.c`, compilado para WebAssembly,
que guarda os quadros de referência na memória dele entre uma chamada e
outra.

```mermaid
sequenceDiagram
    autonumber
    participant P as Player<br/>index.html
    participant W as Worker<br/>nvdr-tasks.js
    participant V as nvdrv.js<br/>SequenceDecoder
    participant B as nvdr-wasm.js<br/>wasmSequence()
    participant C as nvdr.wasm<br/>nvdrv_decode_*
    participant A as Elemento de áudio

    P->>W: run({op: 'seqOpen', key, bytes})
    W->>V: new SequenceDecoder(bytes)
    V->>V: readSequenceHeader()
    V->>B: wasmSequence(bytes)
    B->>C: nvdr_wasm_alloc(n), copia o arquivo
    B->>C: nvdr_wasm_seq_open(p, n)
    C->>C: nvdrv_decode_open_mem()
    C-->>B: decodificador
    loop a cada quadro, no ritmo do fps
        P->>W: run({op: 'seqNext', key})
        W->>V: next()
        V->>B: seq.next()
        B->>C: nvdr_wasm_seq_next(s)
        C->>C: nvdrv_decode_next(): decodifica em ordem de<br/>codificação até ter o próximo em ordem de exibição
        C-->>B: {índice, tipo, parcial, pixels}
        B-->>W: cópia dos pixels
        W-->>P: quadro (transferido)
        P->>P: showRGB() no canvas
        P->>A: syncSound(): puxa o som se ele se afastou<br/>mais de um décimo de segundo
    end
    P->>W: run({op: 'seqClose', key}) ao voltar ao início
    W->>C: nvdr_wasm_seq_close(): devolve a memória
```

---

## 7. Dentro de um quadro de vídeo

O que `decode_one()` faz com cada quadro, em C (`src/video/nvdrv.c`). Um
quadro P ou B é previsto das referências pelo campo de movimento, e o
que a previsão errou vem num contêiner de imagem comum, o resíduo.

```mermaid
sequenceDiagram
    autonumber
    participant N as decode_one()
    participant H as Cabeçalho compacto
    participant DPB as Quadros guardados<br/>(até 19)
    participant M as Campo de movimento<br/>unpack_vfield()
    participant MC as Compensação<br/>mc.c
    participant R as reconstruct()<br/>o decodificador de imagem

    N->>H: tipo (I, P, B, P2), número de exibição,<br/>o que mudou desde o último quadro da classe
    H-->>N: bloco, vetor global, passos, flags
    alt quadro intra
        N->>R: contexto com os modelos iniciais<br/>das imagens direcionais (formato 22)
    else quadro P ou B
        N->>DPB: find_refs(): a referência antes e a depois
        opt primeiro quadro desta classe no GOP
            N->>N: modelos da classe a partir da<br/>tabela treinada (seqpriors.h)
        end
        N->>M: vetores a partir dos modelos iniciais do campo,<br/>previstos pelos vizinhos e pelo quadro anterior
        M-->>N: um vetor por bloco (e o modo nos B:<br/>para trás, para frente ou média)
        N->>MC: mc_predict_frame(): filtro de 8 taps<br/>a um quarto de pixel, OBMC se ligado
        MC-->>N: previsão
        N->>R: o resíduo, somado à previsão,<br/>com os modelos que a classe deixou
    end
    R-->>N: quadro decodificado
    N->>DPB: guarda o quadro e o campo dele
    Note over N,DPB: nvdrv_decode_next() devolve os quadros<br/>em ordem de exibição e solta os que<br/>nenhum quadro futuro vai usar
```

---

## 8. Mandar por uma rede que perde pacotes

`tools/nvdr_send.mjs` e `tools/nvdr_recv.mjs`, por UDP, sem
retransmissão. A paridade Reed-Solomon tapa a maior parte dos buracos; os
que sobram o decodificador contorna, perdendo só a fatia onde caem.

```mermaid
sequenceDiagram
    autonumber
    participant E as nvdr_encode --slices
    participant S as nvdr_send.mjs
    participant F as nvdr-fec.js
    participant NET as Rede (UDP)
    participant RX as nvdr_recv.mjs
    participant C as nvdr.wasm

    E->>S: foto.nvdr em fatias
    S->>F: pacotes por camada, com paridade:<br/>mais para a cor, menos para o detalhe
    F-->>S: pacotes de dados + pacotes de paridade
    loop no ritmo de --kbps
        S->>NET: pacote
        NET--xRX: alguns se perdem, às vezes em rajadas
        NET->>RX: os outros chegam
    end
    RX->>RX: espera o arquivo ficar inteiro ou<br/>--wait sem nada novo
    RX->>F: recupera o que a paridade permite
    F-->>RX: arquivo, com os intervalos que faltaram
    RX->>C: decode(bytes, holes): nvdr_decode_mem_lossy()
    Note over C: cada fatia de cada camada decodifica<br/>até o primeiro byte que falta,<br/>o resto da imagem sai inteiro
    C-->>RX: imagem
    RX-->>RX: grava o .nvdr e o .png
```

---

## 9. Treinar os modelos iniciais do vídeo

As tabelas de `src/video/seqpriors.h` saem de codificações de treino. Trocar
uma tabela muda o formato: só se faz junto com um número de formato novo.

```mermaid
sequenceDiagram
    autonumber
    actor U as Você
    participant E as nvdrv_encode<br/>com NVDRV_DUMP
    participant D as despejo .bin
    participant T as build/seqpriors<br/>research/seqpriors.c
    participant H as src/video/seqpriors.h

    loop cada clipe, cada q
        U->>E: NVDRV_DUMP=x.bin nvdrv_encode clipe/ --q 24 --jobs 1
        Note over E: grava o formato 21, que parte de<br/>probabilidades iguais, para a tabela<br/>aprender com os clipes e não consigo mesma
        E->>D: modelos de cada classe ao fim de cada GOP,<br/>modelos de cada campo de movimento
    end
    U->>T: seqpriors src/video/seqpriors.h *.bin
    T->>D: lê os despejos
    T->>T: média de cada probabilidade<br/>sobre as vezes em que foi usada
    T->>H: tabelas por classe e do campo
    U->>U: make && make wasm,<br/>e medir com cada clipe fora do treino
```
