#!/usr/bin/env python3
"""将不可变 DEB 上传至既有 Cloudflare R2；只在持有凭据的服务器运行。

输入与 APT 生成器共享身份校验，上传成功后再发布软件源索引。
历史版本永久保留，拒绝同名对象内容变更，不删除桶中的任何对象。
凭据由既有下载发布工具读取，本工具不会复制或打印凭据内容。
"""

import argparse
import hashlib
import importlib.util
import sys
import time
from http.client import IncompleteRead
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

from generate_repository import digest, fail, metadata


# 单次套接字读操作允许等待五分钟，不限制整包或历史包集合的下载总时长。
READ_TIMEOUT = 300
# 每个对象有独立的重试预算，临时断流不重复前面已经校验通过的历史包。
ATTEMPTS = 4


# /// @brief 通过公开下载地址回读一个包，只有完整内容与原始摘要一致才返回。
# /// @param url 来自受信任的公开域名及规范化的包路径，允许写入诊断。
# /// @param checksum 本地 DEB 的 SHA256，与 R2 回读验证共用同一基准。
# /// @param size 由已校验的本地归档提供，不采信中间缓存声明的长度。
# /// @warning 重试只适用于可安全重复的只读 GET，不能用于写入发布清单。
def verify_public(url, checksum, size):
    # 与发布客户端使用相同的标识，公开请求不携带任何 R2 凭据。
    request = Request(url, headers={"User-Agent": "MusicMapMaker-Publisher/1.0"})
    for attempt in range(1, ATTEMPTS + 1):
        # 代理不一定支持 Range；失败时只重读当前包，不跨响应拼接内容。
        actual = hashlib.sha256()
        received = 0
        try:
            with urlopen(request, timeout=READ_TIMEOUT) as response:
                for block in iter(lambda: response.read(1024 * 1024), b""):
                    received += len(block)
                    # 超出已知大小的响应不可能是目标包，避免持续读取无界的错误流。
                    if received > size:
                        fail("public CDN package exceeds expected size: " + url)
                    actual.update(block)
            # 定长分块读取可能在提前 EOF 时仅返回空字节，不抛出 IncompleteRead。
            if received == size:
                # 长度匹配时内容错误属于完整性故障，不能以重试掩盖。
                if actual.hexdigest() != checksum:
                    fail("public CDN package checksum mismatch: " + url)
                return
            reason = "提前断流"
        except HTTPError as error:
            # 状态码错误也携带可读响应体，重试前释放连接；权限和路径错误直接终止。
            error.close()
            if error.code not in (408, 429, 500, 502, 503, 504):
                fail(f"CDN HTTP {error.code}: {url}")
            reason = f"HTTP {error.code}"
        except (URLError, TimeoutError, ConnectionError, IncompleteRead) as error:
            # 建连超时通常由 urllib 包装，读正文时则直接抛出套接字异常。
            cause = error.reason if isinstance(error, URLError) else error
            if not isinstance(cause, (TimeoutError, ConnectionError, IncompleteRead)):
                fail(f"CDN {type(cause).__name__}: {url}")
            reason = type(cause).__name__

        # 父进程在子任务失败时转发标准错误，保留具体归档和已接收的完整块字节数。
        message = f"CDN {url} {reason} ({received}/{size} bytes, {attempt}/{ATTEMPTS})"
        if attempt == ATTEMPTS:
            fail(message)
        # 只在离线发布任务中退避，避免连续打到暂时不可用的边缘节点。
        delay = 2 ** attempt
        print(f"{message}，{delay} 秒后重试", file=sys.stderr, flush=True)
        time.sleep(delay)


# /// @brief 发布全部 DEB，按调用者指定的范围核对归档。
# /// @warning 桶及域名来自受保护的配置，不能由包控制字段指定。
def main():
    # 上传器只在持有既有凭据的服务器运行，不要求本机拥有云访问权。
    # 同一版本的归档必须保持不可变，客户端和 Gentoo 共用相同摘要。
    # 发布失败只停止索引更新，不撤回已经存在的历史对象。
    # CLI 只接收公开域名和输入包；不提供凭据参数或任意对象路径。
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-url", required=True)
    parser.add_argument("--skip-download-verification", action="store_true")
    parser.add_argument("debs", nargs="+")
    args = parser.parse_args()
    # 复用已有严格权限和字段校验，不执行配置文件中的 shell 内容。
    helper = Path("/home/podman/.local/share/mmm-cdn/publish-r2.py")
    spec = importlib.util.spec_from_file_location("mmm_existing_cdn", helper)
    # helper 路径为受维护的固定私有工具路径，不从命令行动态执行代码。
    publisher = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(publisher)
    values = publisher.read_credentials("/home/podman/.config/mmm-cdn/credentials.env")
    # 域名匹配必须先于网络写入，防止软件源链接与上传目标属于不同仓库。
    if args.base_url != "https://" + values["CDN_DOMAIN"]:
        fail("CDN domain differs from protected server configuration")
    # SDK 仅在生产上传时加载，仓库生成与离线单元测试无需此依赖。
    import boto3
    from botocore.config import Config
    # 使用 SDK 默认 TLS 验证和受限重试，不通过公开 CDN 传输上传凭据。
    client = boto3.client(
        "s3", endpoint_url=values["R2_ENDPOINT"],
        aws_access_key_id=values["R2_ACCESS_KEY_ID"],
        aws_secret_access_key=values["R2_SECRET_ACCESS_KEY"], region_name="auto",
        # R2 与公开域名走不同链路，但单次读取应容忍相同的网络停顿。
        config=Config(read_timeout=READ_TIMEOUT, retries={"max_attempts": 3},
                      request_checksum_calculation="when_required",
                      response_checksum_validation="when_required"))
    # 全部包先确定身份和摘要；路径只来自经过白名单校验的控制字段。
    # 大文件摘要按块计算，内存不会随历史包数量增长。
    records = []
    for filename in args.debs:
        # 主生成器提供隔离暂存包，控制字段解析也拒绝其他产品和路径逃逸。
        source = Path(filename).resolve()
        key, _ = metadata(source, "musicmapmaker-next")
        records.append((source, key, digest(source), source.stat().st_size))
    for source, key, checksum, size in records:
        # 精确前缀列表处理对象不存在的正常情况，不吞掉认证或权限错误。
        objects = client.list_objects_v2(Bucket=values["R2_BUCKET"], Prefix=key)
        exists = any(item["Key"] == key for item in objects.get("Contents", []))
        if not exists:
            # 保留原有对象键；不使用 website 部署的清理操作管理 DEB 历史。
            client.upload_file(str(source), values["R2_BUCKET"], key, ExtraArgs={
                "ContentType": "application/vnd.debian.binary-package",
                "ContentDisposition": "attachment",
                "CacheControl": "public, max-age=31536000, immutable",
                "Metadata": {"sha256": checksum}})
        if exists or args.skip_download_verification:
            # 拒绝同修订内容冲突；跳过正文回读时，新对象也必须确认长度和摘要元数据。
            head = client.head_object(Bucket=values["R2_BUCKET"], Key=key)
            if head["ContentLength"] != size or head.get("Metadata", {}).get("sha256") != checksum:
                fail("CDN package metadata differs from local archive: " + key)
        # 检查上传期间的输入稳定性，保证发布索引和本地候选的摘要一致。
        if digest(source) != checksum:
            fail("package changed during CDN upload")
        # 热修复发布不为每份历史包重复下载 R2 与公开 CDN 正文。
        # APT 客户端仍按签名索引内的摘要验证最终收到的包。
        if args.skip_download_verification:
            continue
        body = client.get_object(Bucket=values["R2_BUCKET"], Key=key)["Body"]
        # StreamingBody 生命周期在验证完后结束，不将连接留给后续包。
        actual = hashlib.sha256()
        for block in iter(lambda: body.read(1024 * 1024), b""):
            actual.update(block)
        body.close()
        if actual.hexdigest() != checksum:
            fail("R2 package checksum mismatch")
        # 公开 CDN 下载也必须通过校验，否则不允许软件源切换索引。
        verify_public(args.base_url + "/" + key, checksum, size)
        # 成功输出仅含公开对象路径，不包含 endpoint、桶或认证信息。
        print("CDN verified: " + args.base_url + "/" + key, flush=True)


if __name__ == "__main__":
    main()
