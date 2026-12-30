"""Makes OCI image layouts for tests (VER-SYS-005), with the Python standard
library and nothing else: no container tooling and no registry.

A layer is a list of entries, each a tuple whose first element says what it
is:

    ("dir", name, mode=0o755)
    ("file", name, data, mode=0o644)
    ("symlink", name, target)
    ("hardlink", name, target)
    ("fifo", name)
    ("char", name)                          a device, which a root disk leaves out
    ("whiteout", name)                      `name` of the layers below is gone
    ("opaque", directory)                   and so is all they had in a directory

and may end with a dictionary of more: uid, gid, mtime, xattrs.
"""

import gzip
import hashlib
import io
import json
import pathlib
import tarfile


def digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def layer_tar(entries, format=tarfile.PAX_FORMAT):
    """The tar archive of a layer."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=format) as tar:
        for entry in entries:
            more = entry[-1] if isinstance(entry[-1], dict) else {}
            fields = entry[:-1] if more else entry
            kind, name = fields[0], fields[1]
            info = tarfile.TarInfo(name)
            info.uid = more.get("uid", 0)
            info.gid = more.get("gid", 0)
            info.mtime = more.get("mtime", 1_700_000_000)
            info.pax_headers = {f"SCHILY.xattr.{key}": value
                                for key, value in more.get("xattrs", {}).items()}
            data = None
            if kind == "dir":
                info.type = tarfile.DIRTYPE
                info.mode = fields[2] if len(fields) > 2 else 0o755
            elif kind == "file":
                data = fields[2]
                info.size = len(data)
                info.mode = fields[3] if len(fields) > 3 else 0o644
            elif kind == "symlink":
                info.type = tarfile.SYMTYPE
                info.linkname = fields[2]
                info.mode = 0o777
            elif kind == "hardlink":
                info.type = tarfile.LNKTYPE
                info.linkname = fields[2]
            elif kind == "fifo":
                info.type = tarfile.FIFOTYPE
                info.mode = 0o644
            elif kind == "char":
                info.type = tarfile.CHRTYPE
                info.devmajor, info.devminor = 1, 3
            elif kind == "whiteout":
                directory, _, base = name.rpartition("/")
                info.name = f"{directory}/.wh.{base}" if directory else f".wh.{base}"
                info.size = 0
                data = b""
            elif kind == "opaque":
                info.name = f"{name}/.wh..wh..opq"
                info.size = 0
                data = b""
            else:
                raise ValueError(f"no such kind of entry: {kind}")
            tar.addfile(info, io.BytesIO(data) if data is not None else None)
    return out.getvalue()


def compress(data, how):
    if how == "gzip":
        return gzip.compress(data, mtime=0)
    if how == "none":
        return data
    raise ValueError(f"no such compression: {how}")


def image_config(entrypoint=None, cmd=None, env=None, working_dir=None, user=None,
                 architecture="riscv64", os="linux"):
    config = {}
    if entrypoint is not None:
        config["Entrypoint"] = entrypoint
    if cmd is not None:
        config["Cmd"] = cmd
    if env is not None:
        config["Env"] = env
    if working_dir is not None:
        config["WorkingDir"] = working_dir
    if user is not None:
        config["User"] = user
    return {"architecture": architecture, "os": os, "config": config,
            "rootfs": {"type": "layers", "diff_ids": []}}


def blobs_of(layers, config, compression="gzip"):
    """The blobs of one image, by digest, and its manifest's descriptor."""
    blobs = {}
    descriptors = []
    for entries in layers:
        blob = compress(layer_tar(entries), compression)
        blobs[digest(blob)] = blob
        suffix = "+gzip" if compression == "gzip" else ""
        descriptors.append({"mediaType": f"application/vnd.oci.image.layer.v1.tar{suffix}",
                            "digest": digest(blob), "size": len(blob)})
    config_blob = json.dumps(config).encode()
    blobs[digest(config_blob)] = config_blob
    manifest = json.dumps({
        "schemaVersion": 2,
        "mediaType": "application/vnd.oci.image.manifest.v1+json",
        "config": {"mediaType": "application/vnd.oci.image.config.v1+json",
                   "digest": digest(config_blob), "size": len(config_blob)},
        "layers": descriptors,
    }).encode()
    blobs[digest(manifest)] = manifest
    descriptor = {"mediaType": "application/vnd.oci.image.manifest.v1+json",
                  "digest": digest(manifest), "size": len(manifest),
                  "platform": {"architecture": config["architecture"], "os": config["os"]}}
    return blobs, descriptor


def layout_files(images):
    """The files of a layout holding the given images, each a (blobs,
    descriptor) pair, by their names in it."""
    files = {"oci-layout": json.dumps({"imageLayoutVersion": "1.0.0"}).encode()}
    manifests = []
    for blobs, descriptor in images:
        manifests.append(descriptor)
        for name, blob in blobs.items():
            files["blobs/sha256/" + name.removeprefix("sha256:")] = blob
    files["index.json"] = json.dumps({"schemaVersion": 2, "manifests": manifests}).encode()
    return files


def write_layout(path, files, archive=False):
    """Writes a layout as a directory, or as a tar archive of one."""
    path = pathlib.Path(path)
    if archive:
        with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT) as tar:
            for name in sorted(files):
                info = tarfile.TarInfo(name)
                info.size = len(files[name])
                tar.addfile(info, io.BytesIO(files[name]))
        return
    for name, data in files.items():
        target = path / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)


def make_layout(path, layers, config=None, compression="gzip", archive=False):
    """One image, of the given layers, as a layout at a path."""
    write_layout(path, layout_files([blobs_of(layers, config or image_config(), compression)]),
                 archive)
