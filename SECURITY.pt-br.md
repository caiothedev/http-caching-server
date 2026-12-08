# POLÍTICA DE SEGURANÇA - ᴘᴛ

Este documento descreve os limites de segurança e as precauções operacionais do HTTP Caching Proxy Server.

## Versões com suporte

As correções de segurança são direcionadas ao código mais recente da branch `main`. Atualmente, o projeto não publica uma matriz formal de suporte a versões. Ao reportar um problema, informe o SHA do commit ou a versão testada.

## Modelo de implantação

**Este servidor é um projeto de estudo e desenvolvimento, não um proxy de encaminhamento reforçado e pronto para produção.**

O endereço padrão de escuta é `127.0.0.1:8080`, limitando o acesso à própria máquina. Alterar o endereço de bind para `0.0.0.0` ou outra interface acessível externamente pode expor o proxy a todos os hosts que consigam alcançar essa interface.

O proxy oferece, tudo desativado por padrão:

- Autenticação HTTP Basic no proxy contra um arquivo estático `usuario:senha` (`--auth-file`).
- Lista de endereços/redes IP de clientes permitidos (`--allow-clients`).
- Limite de conexões simultâneas por cliente (`--max-connections-per-client`).
- Timeout de headers da requisição contra clientes *slowloris* (`--header-timeout`, 15 s por padrão, sempre ativo).

Ele não possui:

- Terminação TLS na conexão entre cliente e proxy, então as credenciais Basic trafegam em base64, na prática em texto claro.
- Autorização por usuário, cotas ou limitação de taxa de requisições.
- Senhas com hash ou recarga do arquivo de credenciais; o arquivo é lido uma vez na inicialização e mantido em memória.

Sem `--auth-file` e `--allow-clients`, qualquer pessoa capaz de se conectar a um listener exposto pode enviar requisições através do proxy. Mesmo com eles, não o exponha diretamente à internet pública ou a uma rede não confiável.

## Restrições de CONNECT

O acesso HTTPS pelo proxy utiliza o método HTTP `CONNECT` para estabelecer um túnel TCP. Por padrão, somente a porta de destino `443` é permitida.

Use `--connect-ports` para configurar as portas de destino permitidas. O valor especial `any` remove a restrição de portas e não é recomendado para um serviço exposto.

A restrição de portas não é uma lista de destinos permitidos: ela não restringe nomes de host nem endereços IP de destino.

## Política de acesso a destinos

`--allow-hosts` limita o encaminhamento e o CONNECT aos hosts listados (`*.example.com` cobre subdomínios). `--block-private` recusa destinos cujos endereços resolvidos sejam de loopback, privados, link-local (incluindo os metadados de nuvem em `169.254.169.254`), CGNAT, multicast ou não públicos de outra forma; a verificação acontece após a resolução DNS e o proxy só conecta nos endereços aprovados, o que mitiga *server-side request forgery* (SSRF) contra serviços internos. As duas opções vêm desativadas por padrão. Elas complementam, e não substituem, regras de firewall de saída ou uma rede isolada.

Clientes além de `--max-connections` ou `--max-connections-per-client` recebem `503 Service Unavailable`, e clientes fora de `--allow-clients` recebem `403 Forbidden`, antes de qualquer requisição ser lida; no máximo 64 dessas respostas ficam em andamento ao mesmo tempo, e conexões adicionais são fechadas imediatamente.

## Autenticação

Com `--auth-file`, toda requisição encaminhada e todo CONNECT precisam de credenciais `Proxy-Authorization: Basic` válidas (`407` caso contrário). O header é removido antes do encaminhamento. A verificação leva o mesmo tempo independentemente de onde as credenciais enviadas diferem e percorre todas as entradas, então o tempo não revela qual entrada correspondeu. As falhas são registradas no log com o endereço do cliente e contadas em `auth_failures`.

- Deixe o arquivo de credenciais legível só pelo usuário que executa o proxy (`chmod 600`) e não reutilize essas senhas em outros lugares.
- Credenciais Basic podem ser lidas por quem observar o tráfego entre cliente e proxy; use em redes confiáveis ou dentro de um transporte protegido (VPN, túnel SSH).

Depois que o túnel é estabelecido, o proxy retransmite os bytes e não inspeciona nem armazena em cache o tráfego criptografado da aplicação.

## Considerações sobre HTTP e cache

- O encaminhamento HTTP comum não é criptografado entre o cliente e este proxy. Utilize uma rede confiável ou uma camada de transporte protegida quando essa conexão atravessar uma fronteira de rede.
- As respostas em cache são mantidas na memória do processo. O cache é compartilhado entre os clientes deste proxy; o armazenamento segue as regras implementadas para caches compartilhados, incluindo restrições para `private`, `no-store`, requisições autenticadas, `Set-Cookie` e `Vary: *`.
- Não trate o cache como uma fronteira de confidencialidade entre usuários mutuamente não confiáveis. Não habilite acesso público sem revisar os dados que podem passar pelo proxy.
- O endpoint `/__proxy/stats` fornece contadores operacionais e estatísticas do cache. Sem `--auth-file` ele é público (`--stats on`); com `--auth-file` ele exige as mesmas credenciais por padrão (`--stats auth`, `401` caso contrário). `--stats off` o desativa. A resposta utiliza `Cache-Control: no-store`.
- Os logs de acesso incluem o endpoint do cliente, método e URL da requisição, status da resposta, tamanho da resposta, resultado do cache e tempo decorrido. URLs podem conter informações sensíveis; proteja os logs adequadamente.

## Parser e limites de recursos

O parser HTTP impõe limites ao tamanho dos cabeçalhos, à quantidade de campos de cabeçalho e ao tamanho do corpo da mensagem. Os padrões são 64 KiB para a linha inicial mais os cabeçalhos, 100 campos de cabeçalho e 8 MiB para corpos de requisição; corpos de resposta são transmitidos em streaming com *backpressure*, então o tamanho deles não vira memória do proxy (apenas a cópia mantida para o cache, até `--max-object`, por conexão). O limite padrão é de 16 clientes simultâneos, incluindo túneis CONNECT. O produto configurado de `--max-connections` por `--max-body` não pode exceder 128 MiB. Valores fixos de `Content-Length` são verificados sem reservar antecipadamente todo o corpo declarado antes da chegada dos bytes.

O parser rejeita enquadramentos ambíguos com `Transfer-Encoding` e `Content-Length` simultâneos, enquadramentos malformados, codificações de transferência não suportadas e atualizações de protocolo não suportadas. Somente a codificação de transferência `chunked` é implementada. Essas verificações reduzem ambiguidades de interpretação, mas não substituem o isolamento de rede nem uma revisão de segurança.

O cache possui capacidade total e tamanho máximo por objeto configuráveis. Os limites de conexões e de corpo restringem o armazenamento simultâneo dos corpos de mensagens separadamente do cache. Isso não representa um limite rígido de memória RSS do processo: serialização de respostas, buffers de socket, capacidade dos alocadores, estado do protocolo e metadados do cache também consomem memória.

## Lista de verificação de implantação

- Mantenha o listener em `127.0.0.1`, a menos que o acesso remoto seja explicitamente necessário.
- Se o acesso remoto for necessário, ative `--auth-file`, `--allow-clients` e `--max-connections-per-client`, e ainda assim coloque o proxy atrás de uma fronteira de rede confiável com controles de acesso à rede.
- Ative `--block-private`, e `--allow-hosts` quando o conjunto de destinos for conhecido, em qualquer listener alcançável por clientes não confiáveis.
- Restrinja também o tráfego de saída com regras de firewall; `--connect-ports` sozinho não é uma lista de hosts/IPs permitidos.
- Mantenha a restrição padrão da porta CONNECT, a menos que outras portas sejam necessárias.
- Configure `--cache-size` e `--max-object` de acordo com a memória disponível e o tráfego esperado.
- Proteja os logs e evite registrar ou compartilhar URLs que contenham credenciais ou tokens privados.
- Execute o processo somente com as permissões de sistema operacional e de rede necessárias.
- Mantenha o compilador, Boost, CMake e demais dependências de build atualizados.

## Reportar uma vulnerabilidade

Não divulgue uma vulnerabilidade ainda não corrigida em uma issue pública.

Utilize o recurso privado de reporte de vulnerabilidades do GitHub para este repositório, caso esteja habilitado. Caso contrário, entre em contato com o mantenedor do repositório em particular por um canal listado no perfil do mantenedor no GitHub.

Inclua, sempre que possível:

- Uma descrição concisa do impacto e do componente afetado.
- O SHA do commit, compilador, sistema operacional e opções de build.
- Etapas de reprodução ou uma prova de conceito mínima.
- Logs relevantes com segredos, credenciais e dados pessoais removidos.

Não inclua credenciais válidas, dados privados de usuários ou payloads de exploração que afetem sistemas que você não possui ou não tem autorização para testar.

## Escopo e limitações

Esta política documenta a implementação atual e seus riscos operacionais. Ela não garante que o software esteja livre de vulnerabilidades e não constitui certificação de segurança nem declaração de prontidão para produção.

by caiothedev<br />
#security