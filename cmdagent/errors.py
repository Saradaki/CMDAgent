class CMDAgentError(Exception):
    """Base exception for expected, user-facing errors."""


class ConfigError(CMDAgentError):
    """Configuration is missing or invalid."""


class PermissionDenied(CMDAgentError):
    """An operation violates the configured permission policy."""


class OperationCancelled(CMDAgentError):
    """The user declined an operation."""


class OpenAIError(CMDAgentError):
    """An OpenAI-compatible API request failed."""
