from __future__ import annotations

import json
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any

from . import __version__
from .config import APIConfig
from .errors import OpenAIError


class OpenAIClient:
    """Small OpenAI-compatible HTTP client with model discovery support."""

    def __init__(self, config: APIConfig):
        self.config = config

    def chat(self, messages: list[dict[str, Any]], tools: list[dict[str, Any]]) -> dict[str, Any]:
        if not self.config.resolved_api_key():
            raise OpenAIError(
                "未配置 API Key。请设置环境变量 "
                f"{self.config.api_key_env}，或在配置文件的 api.api_key 中填写。"
            )
        payload: dict[str, Any] = {
            "model": self.config.model,
            "messages": messages,
            "tools": tools,
            "tool_choice": "auto",
            "max_tokens": self.config.max_tokens,
        }
        if self.config.temperature is not None:
            payload["temperature"] = self.config.temperature
        response = self._request_json("POST", "/chat/completions", payload)
        try:
            message = response["choices"][0]["message"]
        except (KeyError, IndexError, TypeError) as exc:
            raise OpenAIError(f"供应商响应缺少 choices[0].message：{_compact_json(response)}") from exc
        if not isinstance(message, dict):
            raise OpenAIError("供应商返回的 message 不是对象。")
        return message

    def list_models(self) -> list[dict[str, str]]:
        models: list[dict[str, str]] = []
        seen: set[str] = set()
        cursor: str | None = None
        for _ in range(50):
            query = {"after": cursor, "limit": "200"} if cursor else None
            response = self._request_json("GET", "/models", query=query)
            data = response.get("data", [])
            if not isinstance(data, list):
                raise OpenAIError("供应商 /models 响应中的 data 不是数组。")
            previous_count = len(models)
            for item in data:
                if isinstance(item, str):
                    item = {"id": item}
                if not isinstance(item, dict) or not item.get("id"):
                    continue
                model_id = str(item["id"])
                if model_id in seen:
                    continue
                seen.add(model_id)
                models.append({
                    "id": model_id,
                    "owned_by": str(item.get("owned_by", "")),
                })
            has_more = bool(response.get("has_more") or response.get("has_next"))
            next_cursor = response.get("next_cursor") or response.get("next") or response.get("next_after")
            if not has_more and not next_cursor:
                break
            cursor = str(next_cursor or (data[-1].get("id") if data and isinstance(data[-1], dict) else ""))
            if not cursor or len(models) == previous_count:
                break
        return models

    def search_models(self, query: str = "", limit: int = 200) -> list[dict[str, str]]:
        models = self.list_models()
        terms = [term.casefold() for term in query.split() if term.strip()]
        if terms:
            models = [
                item for item in models
                if all(term in f"{item['id']} {item.get('owned_by', '')}".casefold() for term in terms)
            ]
        models.sort(key=lambda item: _model_sort_key(item["id"], terms))
        return models[:max(1, limit)]

    def _request_json(
        self,
        method: str,
        endpoint: str,
        payload: dict[str, Any] | None = None,
        query: dict[str, str] | None = None,
    ) -> dict[str, Any]:
        url = self.config.base_url.rstrip("/") + endpoint
        if query:
            url += "?" + urllib.parse.urlencode(query)
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8") if payload is not None else None
        headers = {
            "Accept": "application/json",
            "Content-Type": "application/json",
            "User-Agent": f"CMDAgent/{__version__}",
        }
        api_key = self.config.resolved_api_key()
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"
        headers.update(self.config.extra_headers)

        last_error = ""
        for attempt in range(self.config.max_retries + 1):
            request = urllib.request.Request(url, data=body, headers=headers, method=method)
            try:
                with urllib.request.urlopen(request, timeout=self.config.timeout) as response:
                    raw = response.read().decode("utf-8", errors="replace")
                result = json.loads(raw)
                if not isinstance(result, dict):
                    raise OpenAIError("供应商响应顶层不是 JSON 对象。")
                return result
            except urllib.error.HTTPError as exc:
                raw = exc.read().decode("utf-8", errors="replace")
                last_error = f"HTTP {exc.code}: {_extract_error(raw)}"
                retryable = exc.code == 408 or exc.code == 429 or 500 <= exc.code < 600
                if not retryable or attempt >= self.config.max_retries:
                    break
            except (urllib.error.URLError, TimeoutError) as exc:
                last_error = f"网络错误：{getattr(exc, 'reason', exc)}"
                if attempt >= self.config.max_retries:
                    break
            except json.JSONDecodeError as exc:
                raise OpenAIError(f"供应商返回的不是有效 JSON：{exc}") from exc
            if attempt < self.config.max_retries:
                time.sleep(min(2 ** attempt, 4))
        raise OpenAIError(self._redact(f"请求 {url} 失败：{last_error}"))

    def _redact(self, message: str) -> str:
        key = self.config.resolved_api_key()
        return message.replace(key, "<API_KEY>") if key else message


def _extract_error(raw: str) -> str:
    try:
        payload = json.loads(raw)
        if isinstance(payload, dict):
            error = payload.get("error", payload)
            if isinstance(error, dict) and error.get("message"):
                return str(error["message"])[:2000]
            return _compact_json(payload)[:2000]
    except json.JSONDecodeError:
        pass
    return (raw or "供应商未返回错误详情")[:2000]


def _compact_json(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))[:2000]


def _model_sort_key(model_id: str, terms: list[str]) -> tuple[int, int, str]:
    folded = model_id.casefold()
    if not terms:
        return (2, 0, folded)
    exact = int(all(folded == term for term in terms))
    prefix = int(all(folded.startswith(term) for term in terms))
    return (0 if exact else 1 if prefix else 2, len(model_id), folded)
