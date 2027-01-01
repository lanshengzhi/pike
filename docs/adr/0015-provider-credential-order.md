# ADR-0015: Provider Credential Order

- Status: accepted

For every model provider, an inline key (`--api-key`) takes precedence over a login in the Provider Credential Store (OAuth or API key), which takes precedence over an environment variable. If none supplies a credential, an explicit authentication header can satisfy the route. Pike also permits unauthenticated loopback access when the route names no `api_key_env`.

An operator can override a login for one invocation. A variable exported for another program must not silently change the account paying for a request. Naming a variable in `api_key_env` selects where to look for an environment key without promoting it above a login. Explicitly switching a provider to environment authentication with `pike provider add --api-key-env` removes its stored login.

A refused OAuth refresh fails the request. Falling back to an environment key could silently move the operator from a subscription to metered billing. The selected credential also determines the authentication scheme and any login-specific endpoint, so an unused login cannot redirect a request made with an inline API key.
