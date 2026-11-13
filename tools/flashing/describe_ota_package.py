"""生成平台上传所需的 OTA 元数据，产物只包含应用固件，不签名或写入设备。"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec


def main():
    """验证实际镜像版本、型号、大小和公钥，输出 MAIN/FIRMWARE 包的摘要与安装边界。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', default='build')
    parser.add_argument('--public-key', default='main/services/ota/trusted_public_key.pem')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    build = Path(args.build_dir).resolve()
    public = serialization.load_pem_public_key(Path(args.public_key).read_bytes())
    if not isinstance(public, ec.EllipticCurvePublicKey) or not isinstance(public.curve, ec.SECP256R1):
        raise ValueError('信任公钥必须为 SPKI P-256。')
    der = public.public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    description = json.loads((build / 'project_description.json').read_text(encoding='utf-8'))
    binary_path = build / description['app_bin']
    binary = binary_path.read_bytes()
    if len(binary) > 0x1F0000:
        raise ValueError('应用超出 OTA 槽位容量。')
    identity = (root / 'main/services/ota/deskbuddy_identity.h').read_text(encoding='utf-8')
    values = dict(re.findall(r'#define DESKBUDDY_(FIRMWARE_VERSION|PRODUCT_KEY|HARDWARE_MODEL|MODULE_CODE) "([^"]+)"', identity))
    if values['FIRMWARE_VERSION'] != description['project_version']:
        raise ValueError('构建版本和身份头不一致，请重新构建。')
    # ESP-IDF 标准镜像描述位于 24 字节镜像头、8 字节首段头之后，版本在描述内偏移 16。
    if len(binary) < 80 or struct.unpack_from('<I', binary, 32)[0] != 0xABCD5432:
        raise ValueError('文件不是包含 ESP-IDF 应用描述的标准 app.bin。')
    image_version = binary[48:80].split(b'\0', 1)[0].decode('ascii')
    if image_version != values['FIRMWARE_VERSION']:
        raise ValueError('实际二进制版本与构建描述不一致，请重新构建。')
    # 同版本修改硬件型号也必须重建，不能仅通过生成元数据给旧镜像改名。
    if values['HARDWARE_MODEL'].encode('ascii') + b'\0' not in binary:
        raise ValueError('实际二进制缺少当前硬件型号，请重新构建。')
    compiled_key = public.public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
    if compiled_key not in binary:
        raise ValueError('指定的公钥未进入应用镜像，请与构建时的信任公钥保持一致。')
    if values['MODULE_CODE'].encode('ascii') + b'\0' not in binary:
        raise ValueError('实际二进制缺少当前模块编码，请重新构建。')
    metadata = dict(productKey=values['PRODUCT_KEY'], hardwareModel=values['HARDWARE_MODEL'],
                    moduleCode=values['MODULE_CODE'], artifactType='FIRMWARE', version=description['project_version'],
                    fileSize=len(binary), sha256=hashlib.sha256(binary).hexdigest(),
                    signAlg='SHA256withECDSA', signingKeyId=hashlib.sha256(der).hexdigest(), installHandler='firmware')
    destination = build / 'ota-package.json'
    destination.write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    print(f'OTA 包：{binary_path}\n版本：{metadata["version"]}，大小：{len(binary)}\n元数据：{destination}')


if __name__ == '__main__':
    main()
