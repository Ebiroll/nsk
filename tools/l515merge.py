#!/usr/bin/env python3
"""Merges a recording made with tools/l515record.py, during which the
camera was moved, into one coloured point cloud.

    python3 tools/l515merge.py walk.npz --ply room.ply --splat room-splat.ply

For every depth frame it finds where the camera was: it starts from the
frame before, turned by what the gyro measured in between, and then fits
the frame's points to the model built so far (point-to-plane ICP). Frames
that have a colour picture close in time are coloured and added to the
model. Printed at the end: the path, and how well the gyro and the fit
agree on the turning, which tells whether the gyro's axes are read right.

    --ply FILE, --splat FILE   as tools/l515cloud.py writes them
    --voxel MM      one point for each cube of this size in the result (4)
    --near MM, --far MM        keep depth in this range (250 to 4000)
    --no-gyro       do not use the gyro for the first guess
    --png FILE      a check picture: the cloud from three sides
    --poses FILE    the camera's position and rotation for each frame (numpy)
Needs numpy and open3d (pip install open3d).
"""
import argparse
import math
import sys

import numpy as np
import open3d as o3d

from l515cloud import parse_calibration, view, write_ply, write_png, write_splat, yuy2_to_rgb

UNIT_M = 0.00025
GYRO_RAD_S = math.radians(0.1)


def rotation(w):
    """The rotation for a turn of |w| radians about w (Rodrigues)."""
    angle = np.linalg.norm(w)
    if angle < 1e-12:
        return np.eye(3)
    k = w / angle
    K = np.array([[0, -k[2], k[1]], [k[2], 0, -k[0]], [-k[1], k[0], 0]])
    return np.eye(3) + math.sin(angle) * K + (1 - math.cos(angle)) * K @ K


def angle_of(R):
    return math.degrees(math.acos(max(-1.0, min(1.0, (np.trace(R) - 1) / 2))))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("recording")
    ap.add_argument("--ply")
    ap.add_argument("--splat")
    ap.add_argument("--poses")
    ap.add_argument("--png")
    ap.add_argument("--voxel", type=float, default=4)
    ap.add_argument("--near", type=float, default=250)
    ap.add_argument("--far", type=float, default=4000)
    ap.add_argument("--no-gyro", action="store_true")
    a = ap.parse_args()

    d = np.load(a.recording)
    depth, dt_us = d["depth"], d["depth_us"]
    colour, ct_us, (pw, ph) = d["colour"], d["colour_us"], d["colour_size"]
    cal = parse_calibration(d["calibration"].tobytes())
    n, h, w = depth.shape
    if "depth_mirrored" not in d or d["depth_mirrored"]:   # a recording from the driver that sent the depth
        depth = depth[:, :, ::-1]                          # picture mirrored (before 2026-12-15, 11 h)
    if (w, h) not in cal["depth"] or (int(pw), int(ph)) not in cal["colour"]:
        sys.exit("the recording has no calibration for %d x %d depth and %d x %d colour" % (w, h, pw, ph))
    fx, fy, ppx, ppy = cal["depth"][(w, h)]
    cfx, cfy, cpx, cpy, (k1, k2, p1, p2, k3) = cal["colour"][(int(pw), int(ph))]
    uu, vv = np.meshgrid(np.arange(w), np.arange(h))

    gyro = d["imu"][d["imu"][:, 0] == 2]
    gt = gyro[:, 4].astype(np.float64)
    # The sensor's x and z point opposite to the camera's (x right, y down, z forward). Found by
    # trying: with this reading the gyro alone predicts how two frames fit to 0.6 degrees, with each
    # other one to 6 degrees or more.
    gw = gyro[:, 1:4] * GYRO_RAD_S * np.array([-1, 1, -1])
    still = gt < gt[0] + 0.5e6 if len(gt) else np.zeros(0, bool)
    bias = gw[still].mean(0) if still.sum() > 20 and np.all(gw[still].std(0) < math.radians(0.5)) else np.zeros(3)
    print("%d depth frames in %.1f s, %d colour pictures, %d gyro samples; gyro at rest %s deg/s"
          % (n, (dt_us[-1] - dt_us[0]) / 1e6, len(colour), len(gyro), np.round(np.degrees(bias), 3)))

    def turned(t0, t1):
        """How the camera turned between two times of the board's clock, by the gyro."""
        R = np.eye(3)
        i0, i1 = np.searchsorted(gt, [t0, t1])
        for i in range(i0, i1):
            step = (min(gt[i + 1], t1) if i + 1 < len(gt) else t1) - max(gt[i], t0)
            R = R @ rotation((gw[i] - bias) * step / 1e6)
        return R

    def cloud(i):
        z = depth[i].astype(np.float32) * UNIT_M
        z[(z < a.near / 1000) | (z > a.far / 1000)] = 0
        # points on an edge between near and far are measured somewhere in between: leave them out
        edge = np.zeros(z.shape, bool)
        for sy, sx in ((0, 1), (1, 0)):
            jump = np.abs(z[sy:, sx:] - z[:h - sy, :w - sx]) > 0.03 * np.maximum(z[sy:, sx:], 0.3)
            edge[sy:, sx:] |= jump
            edge[:h - sy, :w - sx] |= jump
        keep = (z > 0) & ~edge
        zz = z[keep]
        return np.stack([(uu[keep] - ppx) / fx * zz, (vv[keep] - ppy) / fy * zz, zz], axis=1).astype(np.float64)

    def coloured(points, picture):
        pc = points @ cal["rotation"].T + cal["translation_mm"] / 1000
        x, y = pc[:, 0] / pc[:, 2], pc[:, 1] / pc[:, 2]
        r2 = x * x + y * y
        f = 1 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2
        x, y = x * f, y * f
        x, y = x + 2 * p1 * x * y + p2 * (r2 + 2 * x * x), y + 2 * p2 * x * y + p1 * (r2 + 2 * y * y)
        cu, cv = np.round(x * cfx + cpx).astype(int), np.round(y * cfy + cpy).astype(int)
        inside = (cu >= 0) & (cu < pw) & (cv >= 0) & (cv < ph)
        return points[inside], picture[cv[inside], cu[inside]]

    track_voxel = 0.02
    def prepared(points):
        p = o3d.geometry.PointCloud(o3d.utility.Vector3dVector(points)).voxel_down_sample(track_voxel)
        p.estimate_normals(o3d.geometry.KDTreeSearchParamHybrid(radius=0.08, max_nn=30))
        return p

    pose = np.eye(4)                                       # the camera in the world: the first frame is the world
    poses, fit, gyro_deg, icp_deg, differ = [], [], 0.0, 0.0, []
    model = o3d.geometry.PointCloud()                      # for the fit: coarse, with normals
    result = o3d.geometry.PointCloud()                     # coloured
    added = lost = 0
    for i in range(n):
        points = cloud(i)
        if len(points) < 2000:
            poses.append(pose.copy())
            continue
        frame = prepared(points)
        if i and len(model.points):
            guess = pose.copy()
            Rg = np.eye(3) if a.no_gyro or not len(gt) else turned(dt_us[i - 1], dt_us[i])
            guess[:3, :3] = pose[:3, :3] @ Rg
            r = o3d.pipelines.registration.registration_icp(
                frame, model, 0.06, guess, o3d.pipelines.registration.TransformationEstimationPointToPlane(),
                o3d.pipelines.registration.ICPConvergenceCriteria(max_iteration=40))
            if r.fitness < 0.35:
                lost += 1                                  # not enough of the frame lies on the model: keep the guess
                pose = guess
            else:
                step = np.linalg.inv(pose) @ r.transformation
                gyro_deg += angle_of(Rg)
                icp_deg += angle_of(step[:3, :3])
                differ.append(angle_of(Rg.T @ step[:3, :3]))
                pose = np.array(r.transformation)
            fit.append(r.fitness)
        poses.append(pose.copy())
        frame.transform(pose)
        model += frame
        model = model.voxel_down_sample(track_voxel)
        model.estimate_normals(o3d.geometry.KDTreeSearchParamHybrid(radius=0.08, max_nn=30))
        j = int(np.argmin(np.abs(ct_us - dt_us[i])))
        if abs(int(ct_us[j]) - int(dt_us[i])) < 90000:     # a colour picture from the same moment
            pts, cols = coloured(points, yuy2_to_rgb(colour[j].tobytes(), int(pw), int(ph)))
            c = o3d.geometry.PointCloud(o3d.utility.Vector3dVector(pts @ pose[:3, :3].T + pose[:3, 3]))
            c.colors = o3d.utility.Vector3dVector(cols / 255.0)
            result += c
            added += 1
            if added % 8 == 0:
                result = result.voxel_down_sample(a.voxel / 1000)
    result = result.voxel_down_sample(a.voxel / 1000)
    poses = np.array(poses)
    path = np.linalg.norm(np.diff(poses[:, :3, 3], axis=0), axis=1).sum()
    print("camera path %.2f m, ends %.2f m from the start, turned %.1f degrees from the start"
          % (path, np.linalg.norm(poses[-1, :3, 3]), angle_of(poses[-1, :3, :3])))
    if fit:
        print("fit: %d frames, on average %.0f %% of a frame's points on the model, %d frames not fitted"
              % (len(fit), 100 * np.mean(fit), lost))
    if differ:
        print("turning, summed over the frames: gyro %.1f degrees, fit %.1f degrees; they differ by %.2f degrees a frame"
              % (gyro_deg, icp_deg, np.mean(differ)))
    pts = np.asarray(result.points)
    cols = (np.asarray(result.colors) * 255).astype(np.uint8)
    print("%d coloured frames added, %d points" % (added, len(pts)))
    if a.png and len(pts):
        tw, th = 640, 480
        f = fx * tw / w * 0.8
        write_png(a.png, np.concatenate([view(pts, cols, 0, 0, tw, th, f), view(pts, cols, math.radians(40), 0, tw, th, f),
                                         view(pts, cols, 0, math.radians(-50), tw, th, f)], axis=1))
        print("stored %s (the cloud from the first camera position, from the left, from above)" % a.png)
    if a.poses:
        np.save(a.poses, poses)
    if a.ply and len(pts):
        write_ply(a.ply, pts, cols)
        print("stored", a.ply)
    if a.splat and len(pts):
        write_splat(a.splat, pts, cols, np.full(len(pts), a.voxel / 1000 * 0.75))
        print("stored", a.splat)


if __name__ == "__main__":
    main()
