# Saimo TV Downloader

Programa em C++ com interface GTK3 leve para pesquisar, listar e baixar filmes e séries do [Saimo TV](https://saimotv.com/).

## Recursos

- **Pesquisar**: busca por título em filmes e séries (catálogo via sitemaps do site) e ordena por relevância.
- **Listar**: navega pelas páginas de Filmes e Séries do site (Anterior/Próxima).
- **Séries**: ao selecionar uma série, lista todos os episódios por temporada.
- **Baixar**: salva o MP4 escolhido em `~/Downloads` (ou no local escolhido), salvando também o pôster na mesma pasta quando disponível. Mostra progresso, tamanho baixado, velocidade e tempo restante. Se a primeira fonte do site estiver fora do ar, tenta automaticamente as próximas fontes da página.
- **Retomar download**: se o download cair ou a conexão falhar, o arquivo parcial (`.part`) é mantido e o download continua de onde parou ao clicar em **Baixar** novamente (ou automaticamente entre fontes/tentativas).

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

1. Digite um título e pressione **Pesquisar**, ou escolha **Filmes/Séries** e clique em **Listar**.
2. Selecione um filme ou uma série. Para séries, escolha um episódio na lista de baixo.
3. Clique em **Baixar selecionado** (ou dê duplo clique no episódio), escolha onde salvar e acompanhe o progresso.

## Observações

- O site não expõe busca oficial; a pesquisa é feita sobre os catálogos de URLs do próprio site (os nomes exibidos na busca vêm do endereço, sem acentos).
- O download baixa a primeira fonte MP4 que responder; alguns títulos antigos podem ter todas as fontes expiradas no site.
