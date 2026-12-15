# Saimo TV Downloader

Programa em C++ com interface GTK3 escura (estilo Netflix: sidebar, hero, abas e cards) para pesquisar, listar, baixar e **assistir online** filmes e séries do [Saimo TV](https://saimotv.com/).

## Recursos

- **Home**: hero com o item selecionado (backdrop recortado do pôster), abas **Todos / Filmes / Séries / Baixados**, seção **Continuar assistindo** em cards laterais 16:9 com o frame do vídeo na posição onde parou (ver abaixo) e grade de cards em pôster vertical (200×300) com selo de tipo (Filme/Série), estado e barra de progresso durante o download. Paginação Anterior/Próxima e alternância grade/lista. O nome do app fica no header (compacto), ao lado da busca, e o item ativo da sidebar usa apenas a barra lateral na cor de destaque (texto branco, sem sombra).
- **Pesquisar**: busca por título em filmes e séries (catálogo via sitemaps do site), ordenada por relevância.
- **Filtros** (botão **Filtros** no topo): combináveis com a busca textual.
  - **Ano**: ano exato (`2024`) ou faixa (`2020-2024`), filtrando pela meta dos itens já carregados.
  - **Gênero**: combo alimentado pelas páginas de gênero do próprio site (`/filmes/genero/<slug>` e `/series/genero/<slug>`); ao selecionar, carrega a listagem daquela página respeitando a aba Filmes/Séries/Todos.
  - **Atores**: para **séries**, consulta a API gratuita do [TVmaze](https://api.tvmaze.com/) (sem cadastro/chave: busca a pessoa e lista as séries em que atuou via `/people/{id}/castcredits?embed=show`) e cruza com os títulos do catálogo. Para **filmes** (e se o TVmaze não responder), verifica o **Elenco** das páginas de detalhe do site. **Limite do caminho pelo site: primeiros 30 itens** do conjunto atual (a barra de status mostra o progresso).
  - **Subgênero**: palavra casada contra os gêneros registrados na página de detalhe de cada título (primeiros 30 itens).
  - **Diretor**: nome casado contra a **Direção** da página de detalhe (primeiros 30 itens).
  - **Limpar filtros** recarrega o catálogo/busca atual sem filtros.
- **Séries**: ao selecionar uma série, lista temporadas e episódios com **Baixar** e **Assistir** por episódio, além de **Baixar temporada**.
- **Baixar temporada**: baixa todos os episódios da temporada selecionada em sequência, reusando a retomada (`.part`) por episódio. O progresso agregado aparece como "Episódio X/Y ..."; se um episódio falhar, os seguintes continuam e as falhas são listadas ao final. O pôster é salvo uma única vez.
- **Baixar**: salva o MP4 na pasta configurada (sem diálogo de "salvar como"), com pôster na mesma pasta quando disponível. Mostra progresso, tamanho, velocidade e tempo restante. Se a primeira fonte estiver fora do ar, tenta automaticamente as próximas fontes da página. Se o download cair, o parcial (`.part`) é mantido e continua de onde parou ao clicar em **Baixar** de novo.
- **Assistir (streaming)**: resolve as fontes MP4 da página (mesma extração/fallback do download) e abre o player externo encontrado no `PATH`, nesta ordem: `mpv`, `vlc`, `totem`, `gst-play-1.0` — sem baixar o arquivo para disco e sem bloquear a interface. No Windows, usa a abertura padrão do sistema. Se nenhum player estiver disponível, a barra de status avisa.
- **Downloads** (sidebar): download ativo com progresso/informações e histórico recente do que terminou.
- **Library** (sidebar): escaneia a pasta configurada por `.mp4`/`.part` (recursivo); usa o título do `info.json` quando existe e permite **Assistir** o arquivo local no player externo.
- **Continuar assistindo / Favoritos / Assistir mais tarde**: ao assistir (streaming ou arquivo local), o programa grava no cache local (`watch-history.txt` na pasta de configuração) a minutagem em que parou (capturada via IPC do **mpv**; com outros players vale a última posição conhecida) e você volta de onde parou pelo botão **Continuar** — o mpv recebe `--start=`, o VLC `--start-time=`. O card de "Continuar assistindo" é lateral (16:9) e mostra o **frame do vídeo exatamente na posição onde parou**, extraído com `ffmpeg` (busca rápida e, se falhar, busca precisa) e guardado em cache em `thumbs/` na pasta de configuração; sem frame disponível, usa o pôster recortado. **Favoritos** e **Assistir mais tarde** são páginas próprias na sidebar (com grade de pôsteres verticais); na tela de detalhes dá para alternar ambas as listas, e cada card tem botão **✕** para remover o item daquela lista (em "Continuar assistindo", remove o progresso mantendo favorito/lista, se houver).
- **Settings** (sidebar):
  - **Pasta de download** configurável (campo + botão Selecionar...), persistida em `~/.config/saimotv-downloader/config.txt` (`download_folder=...`, `create_subfolders=0/1`, `accent_color=#RRGGBB`; no Windows em `%APPDATA%\saimotv-downloader\config.txt`). Sem configuração, o padrão é `~/Downloads`.
  - **Criar subpastas automaticamente**: Filme → `<pasta>/<Título do filme>/<arquivo>.mp4`; Série → `<pasta>/<Série>/Temporada N/<arquivo>.mp4`.
  - **Cor de destaque**: seletor de cor aplicado na hora em botões, selos, progresso e seleção (padrão `#E50914`) e salvo no `config.txt`.
- **Metadados `info.json`**: ao concluir um download (filme ou episódio), grava `info.json` com `tipo`, `titulo`, `meta` crua, `ano` (quando extraível), `generos`, `elenco`, `direcao`, `sinopse`, `url`, `poster_url` e, para séries, `temporadas` com episódios (`numero`, `versao`, `url`). Fica na pasta do filme (ou na pasta padrão, com subpastas desligadas) e na pasta raiz da série. O pôster continua sendo salvo ao lado do vídeo, respeitando as subpastas.

## Instalar (um comando)

Linux:

```bash
curl -fsSL https://raw.githubusercontent.com/raillen/movie-downloader/main/install.sh | bash
```

Windows (PowerShell):

```powershell
powershell -ExecutionPolicy Bypass -c "irm https://raw.githubusercontent.com/raillen/movie-downloader/main/install.ps1 | iex"
```

O instalador baixa o release mais recente e instala em `~/.local/bin/saimotv-downloader` (Linux, com atalho no menu) ou em `%LOCALAPPDATA%\Programs\SaimoTVDownloader` (Windows, com atalho na área de trabalho e no menu Iniciar).

## Dependências (Debian/Ubuntu)

```bash
sudo apt install build-essential cmake pkg-config libgtk-3-dev libcurl4-openssl-dev
```

Para **Assistir**, é preciso um player no `PATH` (`mpv`, `vlc`, `totem` ou `gst-play-1.0`). O GStreamer **não** é dependência de compilação do programa.

## Compilar

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Executar

```bash
./build/saimotv-downloader
```

## Uso

1. Use as abas **Todos/Filmes/Séries** ou digite um título e pressione **Pesquisar** (Enter). Ajuste ano/gênero/atores/subgênero/diretor em **Filtros** se quiser.
2. Clique em um card para ver o item em destaque no hero. **Baixar** baixa filme (ou abre a série); **Assistir** abre o streaming no player externo; **Ver Pôster** mostra o pôster maior. Clicar duas vezes (ou **Detalhes** nas seções pessoais) abre a tela de detalhes: sinopse, ficha técnica, elenco, **Favoritar**/**Assistir mais tarde** e, para séries, episódios com miniatura e **Baixar**/**Assistir**.
3. Numa série, escolha a temporada no combo: **Baixar**/**Assistir** por episódio ou **Baixar temporada** para a temporada inteira.
4. Em **Settings**, defina a pasta padrão, as subpastas automáticas e a cor de destaque. Acompanhe em **Downloads** e reaproveite o conteúdo em **Library**.

## Observações e limites honestos

- O site não expõe busca oficial; a pesquisa é feita sobre os catálogos de URLs do próprio site (os nomes exibidos na busca vêm do endereço, sem acentos).
- O site não fornece nota editorial nos cards e não tem seções de "tendências": o hero mostra o item selecionado (ou o primeiro resultado) e as seções refletem o catálogo carregado e os downloads locais. Quando a própria página de detalhe expõe nota na meta (ex.: `★ 8.7`), ela é exibida como veio do site — nenhuma nota é inventada.
- O pôster do site é retrato (`w342`); nos cards ele é exibido em pôster vertical 200×300 e, no hero, recortado ao centro para landscape.
- Filtros por atores de **filmes**, subgênero e diretor verificam no máximo os **primeiros 30** itens do conjunto atual (páginas de detalhe uma a uma); itens além disso não são verificados. O filtro de atores de **séries** usa o TVmaze e não tem esse limite, mas depende de o título da série no TVmaze coincidir com o título do catálogo do site.
- O download baixa a primeira fonte MP4 que responder; alguns títulos antigos podem ter todas as fontes expiradas no site.
- **Assistir** depende de um player externo instalado e de o site/CDN permitir o acesso direto à fonte MP4; sem player, nada é baixado para disco.
- O site não fornece trailer oficial nos detalhes: a caixa "Trailer Oficial" da tela de detalhes usa o backdrop do pôster e o botão de play assiste ao conteúdo (filme ou primeiro episódio da temporada).
- A posição de onde parou é capturada em tempo real apenas com o **mpv** (via socket IPC); com VLC/outros players a retomada usa a última posição registrada (o VLC recebe `--start-time=`). O frame do card "Continuar assistindo" é gerado com `ffmpeg` (se não estiver instalado, o card usa o pôster recortado) ao fechar o mpv ou ao retomar com posição conhecida, a partir do arquivo local ou do link do stream.
