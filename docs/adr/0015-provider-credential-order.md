# ADR-0015: Provider Credential Order

- Status: accepted

A provider's credential comes from the first of these that exists: the inline key (`--api-key`), the login in the **Provider Credential Store** (OAuth or API key), then the environment variable. The order is Pi's and is the same for every provider.

## Considered Options

- **Environment variable before the login**, as Pike had it: Rejected. A key exported for another program silently replaced a subscription the operator had logged in to, and `/login` appeared to do nothing.
- **Let a variable named by `api_key_env` in `config.json` outrank the login**: Rejected. The login is the later and more deliberate choice, and `pike provider add --api-key-env` already removes a stored login.
- **Fall back to the environment variable when an OAuth refresh fails**: Rejected, as in Pi. It would move the session from a subscription to a metered key without anyone deciding to.

## Consequences

- An operator who relied on a variable overriding a login passes `--api-key`, or removes the login with `pike provider logout <name>`.
- A refused refresh fails the request and names both commands.
- The credential that wins also decides how the request is sent. A key never goes out in OAuth form or to a login's own endpoint because an unused login exists.
