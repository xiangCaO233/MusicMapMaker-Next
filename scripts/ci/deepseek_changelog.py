"""正式发布和程序热修复共用的 DeepSeek 公告请求。

调用方决定 Git 范围、提示词和 Markdown 结构，避免短热修复套用正式版篇幅。
本模块不读仓库、不写公告，完整响应通过检查后才交给各发布入口。
"""

import json
import os
import urllib.error
import urllib.request


# /// @brief 仅提交提示词和本次 Git 上下文，拒绝空白、截断或异常响应。
def generate(system_prompt, user_prompt):
    """沿用网站发布 Runner 的密钥优先级和模型配置。

    密钥只放在请求头，不作为命令行参数，也不记录服务端可能回显的正文。
    固定非流式响应，避免把生成中途断开的半篇公告当作成功结果。
    """
    # 先解析凭据再创建请求，避免空密钥请求被当作临时服务故障。
    env = os.environ
    key = env.get('DEEPSEEK_APIKEY') or env.get('DEEPSEEK_API_KEY')
    if not key:
        raise ValueError('未设置 DEEPSEEK_APIKEY 或 DEEPSEEK_API_KEY')
    # 与旧版网站入口一致，未设置模型或显式传入空字符串时采用默认模型。
    # 两类发布使用同一组可覆盖的推理参数，提示词负责区分输出要求。
    payload = {
        'model': env.get('DEEPSEEK_MODEL') or 'deepseek-v4-flash',
        'messages': [
            {'role': 'system', 'content': system_prompt},
            {'role': 'user', 'content': user_prompt},
        ],
        'stream': False,
        'temperature': float(env.get('DEEPSEEK_TEMPERATURE', '0.2')),
        'max_tokens': int(env.get('DEEPSEEK_MAX_TOKENS', '12000')),
        'thinking': {'type': env.get('DEEPSEEK_THINKING', 'enabled')},
        'reasoning_effort': env.get('DEEPSEEK_REASONING_EFFORT', 'low'),
    }
    # 使用固定 HTTPS 入口，提交记录只作为 JSON 数据发送。
    # 中文内容统一按 UTF-8 编码，避免受 Runner 默认字符集影响。
    request = urllib.request.Request(
        'https://api.deepseek.com/chat/completions',
        data=json.dumps(payload, ensure_ascii=False).encode('utf-8'),
        headers={'Content-Type': 'application/json', 'Authorization': f'Bearer {key}'},
        method='POST',
    )
    # 失败必须阻断候选生成，不能把上次发布的公告当作本次结果。
    try:
        with urllib.request.urlopen(request, timeout=int(env.get('DEEPSEEK_TIMEOUT', '300'))) as response:
            data = json.loads(response.read().decode('utf-8'))
    except urllib.error.HTTPError as error:
        raise RuntimeError(f'DeepSeek HTTP {error.code}') from None
    # 不转储错误响应，避免将服务端诊断和提交正文泄漏进公开日志。
    # 连接失败、超时与非法 JSON 保留各自异常，交由发布任务处理。
    # 只取最终回答，不允许把 reasoning_content 当成公告正文。
    try:
        choice = data['choices'][0]
        content = choice['message']['content']
    except (KeyError, IndexError, TypeError) as error:
        raise ValueError('DeepSeek 响应缺少公告正文') from error
    # 即使部分文本看起来已符合 Markdown 格式，长度截断也可能漏掉修复。
    if choice.get('finish_reason') != 'stop':
        raise ValueError(f"DeepSeek 公告未完整生成，结束原因为 {choice.get('finish_reason')}")
    # 某些异常响应带有空值或结构化内容，不能直接序列化为用户可见文本。
    if not isinstance(content, str):
        raise ValueError('DeepSeek 公告正文类型错误')
    # 仅去除完整的外层围栏，保留正文内部的 Markdown。
    content = content.strip()
    if content.startswith('```'):
        lines = content.splitlines()
        if len(lines) < 2 or lines[-1].strip() != '```':
            raise ValueError('DeepSeek 公告围栏未闭合')
        content = '\n'.join(lines[1:-1]).strip()
    # 仅含空白或空围栏时，调用方即使能补齐标题也没有可发布内容。
    if not content:
        raise ValueError('DeepSeek 公告正文为空')
    return content
